#ifndef GAYBAR_WORKSPACE_NVME_WORK_H
#define GAYBAR_WORKSPACE_NVME_WORK_H
#include "disk.h"
#include <rvvm/rvvm_blk.h>
#include <rvvm/rvvm_pci.h>

struct nvme_device;
/* One native disk credit. Each turn consumes at most one SQE and one bounded
 * transfer. Guest command lengths and queue depths are independent of this
 * quantum. All calls take place on the single Wasm machine owner. */
struct nvme_device *gb_nvme_create(rvvm_machine_t *machine, uint64_t capacity,
                                   rvvm_pci_addr_t address);
bool gb_nvme_runnable(struct nvme_device *dev);
bool gb_nvme_next(struct nvme_device *dev, uint32_t credit, struct workspace_request *request);
bool gb_nvme_copy_write(struct nvme_device *dev, uint64_t ticket, void *out, uint32_t length);
bool gb_nvme_finish(struct nvme_device *dev, uint64_t ticket, int status, const void *bytes,
                    uint32_t length);
#endif
