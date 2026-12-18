/* Included by the pinned RVVM NVMe controller in its single-owner build. */
static void workspace_prp_begin(struct workspace_prp *p, const uint8_t *sqe, uint32_t length)
{
    uint64_t first = read_uint64_le(sqe + NVME_SQE_PRP1);
    uint32_t available = (uint32_t)(NVME_PAGE_SIZE - (first & NVME_PAGE_MASK));
    *p = (struct workspace_prp){.address = first,
                                .next = read_uint64_le(sqe + NVME_SQE_PRP2),
                                .left = length,
                                .page_left = available,
                                .direct = length <= available + NVME_PAGE_SIZE};
}
static bool workspace_read_pointer(nvme_dev_t *dev, uint64_t address, uint64_t *out)
{
    uint8_t bytes[8];
    if ((address & 7) || !rvvm_pci_read_dma(dev->func, address, bytes, sizeof(bytes)))
        return false;
    *out = read_uint64_le(bytes);
    return true;
}
/* Establish each physical range once. A list link consumes no data page.
 * Every successful call advances the logical transfer by a positive amount. */
static bool workspace_span(nvme_dev_t *dev, struct workspace_prp *p, uint32_t limit,
                           struct workspace_segment *s)
{
    if (!p->page_left) {
        uint64_t page = p->next;
        if (!p->direct) {
            if ((p->next & NVME_PAGE_MASK) == NVME_PAGE_SIZE - 8 && p->left > NVME_PAGE_SIZE) {
                if (!workspace_read_pointer(dev, p->next, &p->next) || (p->next & NVME_PAGE_MASK))
                    return false;
            }
            if (!workspace_read_pointer(dev, p->next, &page) || p->next > UINT64_MAX - 8)
                return false;
            p->next += 8;
        }
        if (page & NVME_PAGE_MASK)
            return false;
        p->address = page;
        p->page_left = NVME_PAGE_SIZE;
    }
    uint32_t n = EVAL_MIN(limit, EVAL_MIN(p->left, p->page_left));
    if (!n || p->address > UINT64_MAX - n)
        return false;
    *s = (struct workspace_segment){p->address, n};
    p->address += n;
    p->left -= n;
    p->page_left -= n;
    return true;
}
static bool workspace_segments(nvme_dev_t *dev, uint32_t limit)
{
    struct workspace_nvme *w = &dev->work;
    w->bytes = w->segments = 0;
    while (w->prp.left && w->bytes < limit) {
        struct workspace_segment next;
        if (!workspace_span(dev, &w->prp, limit - w->bytes, &next))
            return false;
        if (w->segments &&
            w->span[w->segments - 1].address + w->span[w->segments - 1].length == next.address)
            w->span[w->segments - 1].length += next.length;
        else {
            if (w->segments >= STATIC_ARRAY_SIZE(w->span))
                return false;
            w->span[w->segments++] = next;
        }
        w->bytes += next.length;
    }
    return w->bytes != 0;
}
static bool workspace_dma(nvme_dev_t *dev, void *bytes, bool to_guest)
{
    struct workspace_nvme *w = &dev->work;
    uint8_t *at = bytes;
    for (uint32_t i = 0; i < w->segments; ++i) {
        struct workspace_segment s = w->span[i];
        if (to_guest ? !rvvm_pci_write_dma(dev->func, s.address, at, s.length)
                     : !rvvm_pci_read_dma(dev->func, s.address, at, s.length))
            return false;
        at += s.length;
    }
    return true;
}
static void workspace_end(nvme_dev_t *dev, uint32_t status)
{
    struct workspace_nvme *w = &dev->work;
    if (w->shutdown_barrier) {
        w->shutdown_done = !status;
        w->fatal = status != 0;
    } else {
        if (w->disable_cache && !status)
            dev->writeback = 0;
        nvme_post(dev, w->cq, w->sqhd_sqid, w->cid, status, 0);
    }
    w->command = 0;
    w->disable_cache = w->shutdown_barrier = false;
}
static bool workspace_lbas(nvme_dev_t *dev, uint64_t first, uint64_t count)
{
    uint64_t sectors = dev->work.capacity >> NVME_LBA_SHIFT;
    return first < sectors && count <= sectors - first;
}
static int workspace_queue(nvme_dev_t *dev)
{
    uint32_t bits = dev->work.ready;
    while (bits) {
        uint32_t after = bits & (~(uint32_t)1 << dev->work.last_queue);
        unsigned sq = (unsigned)__builtin_ctz(after ? after : bits);
        nvme_queue_t *cq = nvme_get_cq(dev, dev->sq[sq].data);
        if (cq && cq->size && !cq->full)
            return (int)sq;
        bits &= ~(1u << sq);
    }
    return -1;
}
/* Admin commands have a separate queue and CQ. A cache-disable command uses
 * the disk credit and holds its place in admin order until its barrier. */
static bool workspace_admin_ready(nvme_dev_t *dev)
{
    struct workspace_nvme *w = &dev->work;
    return (w->ready & 1) && !w->queued_barrier && !w->disable_cache &&
           !(dev->conf & NVME_CC_SHN) && dev->cq[0].size && !dev->cq[0].full;
}
bool gb_nvme_runnable(struct nvme_device *dev)
{
    struct workspace_nvme *w = &dev->work;
    if (w->fatal || !(dev->conf & NVME_CC_EN))
        return false;
    if (w->waiting)
        return workspace_admin_ready(dev);
    if (w->command || w->queued_barrier)
        return true;
    if (dev->conf & NVME_CC_SHN)
        return !w->shutdown_done;
    return workspace_queue(dev) >= 0;
}
static void workspace_begin(nvme_dev_t *dev, unsigned qid)
{
    struct workspace_nvme *w = &dev->work;
    nvme_queue_t *sq = &dev->sq[qid];
    uint32_t entry;
    bool have = nvme_queue_dequeue(sq, &entry);
    if (!have || sq->head == sq->tail)
        w->ready &= ~(1u << qid);
    if (!have)
        return;
    uint8_t sqe[NVME_SQE_SIZE];
    uint64_t base = nvme_queue_addr(sq), displacement = (uint64_t)entry << NVME_SQE_SIZE_SHIFT;
    if (base > UINT64_MAX - displacement ||
        !rvvm_pci_read_dma(dev->func, base + displacement, sqe, sizeof(sqe))) {
        w->fatal = true;
        return;
    }
    uint8_t opcode = sqe[NVME_SQE_CDW0];
    if (!qid) {
        if (opcode == NVME_ADM_SET_FEATURE && sqe[NVME_SQE_CDW10] == NVME_FEAT_VOLATILE_WC &&
            !(read_uint32_le(sqe + NVME_SQE_CDW11) & 1)) {
            w->queued_barrier = true;
            w->barrier_cid = read_uint16_le(sqe + NVME_SQE_CID);
            w->barrier_sqhd = (uint16_t)sq->head;
        } else {
            nvme_cmd_t cmd = {.sqe = sqe, .sqhd_sqid = sq->head, .cq_id = 0};
            nvme_admin_cmd(dev, &cmd);
        }
        return;
    }
    w->cid = read_uint16_le(sqe + NVME_SQE_CID);
    w->sqhd_sqid = sq->head | (qid << 16);
    w->cq = sq->data;
    if (opcode == NVME_IO_READ || opcode == NVME_IO_WRITE) {
        uint64_t lba = read_uint64_le(sqe + NVME_SQE_CDW10);
        uint32_t nlb = (uint32_t)read_uint16_le(sqe + NVME_SQE_CDW12) + 1;
        if (!workspace_lbas(dev, lba, nlb)) {
            workspace_end(dev, NVME_SC_DATA_ERR);
            return;
        }
        w->command = opcode == NVME_IO_READ ? WORKSPACE_READ : WORKSPACE_WRITE;
        w->offset = lba << NVME_LBA_SHIFT;
        w->fua = w->command == WORKSPACE_WRITE &&
                 (!dev->writeback || (read_uint32_le(sqe + NVME_SQE_CDW12) & (1u << 30)));
        workspace_prp_begin(&w->prp, sqe, nlb << NVME_LBA_SHIFT);
    } else if (opcode == NVME_IO_FLUSH)
        w->command = WORKSPACE_FLUSH;
    else if (opcode == NVME_IO_DTSM) {
        if (sqe[NVME_SQE_CDW11] & 4) {
            w->command = WORKSPACE_TRIM;
            workspace_prp_begin(&w->prp, sqe, ((uint32_t)sqe[NVME_SQE_CDW10] + 1) * 16);
        } else
            workspace_end(dev, NVME_SC_SUCCESS);
    } else
        workspace_end(dev, NVME_SC_BAD_OPCODE);
}
bool gb_nvme_next(struct nvme_device *dev, uint32_t credit, struct workspace_request *out)
{
    struct workspace_nvme *w = &dev->work;
    if (!out || w->fatal || !(dev->conf & NVME_CC_EN))
        return false;
    if ((w->waiting || w->command) && workspace_admin_ready(dev))
        workspace_begin(dev, 0);
    if (!credit || w->waiting || w->fatal)
        return false;
    if (!w->command) {
        if (w->queued_barrier) {
            w->queued_barrier = false;
            w->disable_cache = true;
            w->command = WORKSPACE_FLUSH;
            w->cq = 0;
            w->cid = w->barrier_cid;
            w->sqhd_sqid = w->barrier_sqhd;
        } else if (dev->conf & NVME_CC_SHN) {
            if (w->shutdown_done)
                return false;
            w->shutdown_barrier = true;
            w->command = WORKSPACE_FLUSH;
        } else {
            int qid = workspace_queue(dev);
            if (qid < 0)
                return false;
            w->last_queue = (uint8_t)qid;
            workspace_begin(dev, (unsigned)qid);
            if (!w->command)
                return false;
        }
    }
    struct workspace_request r = {.command = w->command};
    if (r.command == WORKSPACE_TRIM) {
        uint8_t range[16];
        if (!workspace_segments(dev, sizeof(range)) || !workspace_dma(dev, range, false)) {
            workspace_end(dev, NVME_SC_DATA_ERR);
            return false;
        }
        uint64_t sectors = read_uint32_le(range + 4), first = read_uint64_le(range + 8);
        if (!sectors) {
            if (!w->prp.left)
                workspace_end(dev, NVME_SC_SUCCESS);
            return false;
        }
        if (!workspace_lbas(dev, first, sectors)) {
            workspace_end(dev, NVME_SC_DATA_ERR);
            return false;
        }
        r.offset = first << NVME_LBA_SHIFT;
        r.length = sectors << NVME_LBA_SHIFT;
    } else if (r.command != WORKSPACE_FLUSH) {
        if (!workspace_segments(dev, EVAL_MIN(credit, (uint32_t)WORKSPACE_IO_QUANTUM))) {
            workspace_end(dev, NVME_SC_DATA_ERR);
            return false;
        }
        r.length = w->bytes;
        r.offset = w->offset;
        r.fua = w->fua;
        w->offset += r.length;
    }
    if (w->ticket == UINT64_MAX) {
        w->fatal = true;
        return false;
    }
    r.ticket = ++w->ticket;
    w->waiting = true;
    *out = r;
    return true;
}
bool gb_nvme_copy_write(struct nvme_device *dev, uint64_t ticket, void *out, uint32_t length)
{
    struct workspace_nvme *w = &dev->work;
    return out && w->waiting && w->command == WORKSPACE_WRITE && w->ticket == ticket &&
           length == w->bytes && workspace_dma(dev, out, false);
}
bool gb_nvme_finish(struct nvme_device *dev, uint64_t ticket, int status, const void *bytes,
                    uint32_t length)
{
    struct workspace_nvme *w = &dev->work;
    if (!w->waiting || w->ticket != ticket || status > 0)
        return false;
    w->waiting = false;
    if (!w->command)
        return true; /* Reset retired its authority while the host still owned the I/O. */
    if (status || (w->command == WORKSPACE_READ
                       ? length != w->bytes || !bytes || !workspace_dma(dev, (void *)bytes, true)
                       : length != 0))
        workspace_end(dev, NVME_SC_DATA_ERR);
    else if (w->command == WORKSPACE_FLUSH || !w->prp.left)
        workspace_end(dev, NVME_SC_SUCCESS);
    return true;
}
