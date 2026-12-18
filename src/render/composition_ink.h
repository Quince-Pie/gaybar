/* Included in the SkParagraph backend. Ranges are decorations over the one
 * fully shaped paragraph, so clause boundaries never split a shaping run. */
struct composition_ink {
    gb_render_composition *frame = nullptr;
    std::vector<gb_preedit_view> layers;
    std::vector<uint8_t> joined;
    uint32_t prefix16 = 0;
    size_t available = 0;
    bool placed = false;
    int read(gb_render_composition *f)
    {
        frame = f;
        if (!f)
            return 0;
        if ((f->overlays.length && !f->overlays.data) || (f->count && !f->positions) ||
            (!f->anchor.identity && (f->anchor.byte || f->anchor.spaces || f->count)))
            return -EINVAL;
        if (f->count > f->workspace / sizeof(gb_preedit_view))
            return -ENOSPC;
        available = f->workspace - (size_t)f->count * sizeof(gb_preedit_view);
        layers.reserve(f->count);
        auto b = f->overlays;
        uint64_t prior = 0;
        for (uint32_t i = 0; i < f->count; ++i) {
            if (b.length < 8 + GB_PREEDIT_HEADER)
                return -EPROTO;
            uint64_t seat = gb_get_u64(b.data);
            uint32_t len = gb_get_u32(b.data + 12);
            gb_preedit_view v;
            if (seat <= prior || len > b.length - 8 || gb_preedit_open({b.data + 8, len}, &v))
                return -EPROTO;
            layers.push_back(v);
            prior = seat;
            uint8_t *reply = f->positions + (size_t)i * 24;
            gb_put_u64(reply, seat);
            gb_cursor_rect_write(reply + 8, {});
            b.data += 8 + len;
            b.length -= 8 + len;
        }
        return b.length ? -EPROTO : 0;
    }
    int insert(gb_text_run *run)
    {
        if (placed)
            return -EPROTO;
        placed = true;
        const auto a = frame->anchor;
        if (a.byte > run->text.length ||
            (a.byte < run->text.length && (run->text.data[a.byte] & 0xc0) == 0x80) ||
            (a.spaces && a.byte != run->text.length))
            return -EINVAL;
        /* Scene validation established scalar boundaries. Count UTF-16 only
         * for the prefix that the paragraph range queries consume. */
        for (uint32_t i = 0; i < a.byte; ++i) {
            uint8_t c = run->text.data[i];
            prefix16 += ((c & 0xc0) != 0x80) + (c >= 0xf0);
        }
        uint64_t size = (uint64_t)run->text.length + a.spaces;
        for (const auto &l : layers)
            size += l.text.length;
        if (size > UINT32_MAX)
            return -EOVERFLOW;
        prefix16 += a.spaces;
        if (layers.empty() && !a.spaces)
            return 0;
        if (size > available)
            return -ENOSPC;
        joined.reserve(static_cast<size_t>(size));
        if (a.byte)
            joined.insert(joined.end(), run->text.data, run->text.data + a.byte);
        joined.insert(joined.end(), a.spaces, ' ');
        for (const auto &l : layers)
            joined.insert(joined.end(), l.text.data, l.text.data + l.text.length);
        if (a.byte < run->text.length)
            joined.insert(joined.end(), run->text.data + a.byte, run->text.data + run->text.length);
        run->text = {joined.data(), static_cast<uint32_t>(size)};
        return 0;
    }
    static SkRect caret(Paragraph &paragraph, uint32_t at, float thickness, float font_size)
    {
        Paragraph::GlyphInfo glyph{};
        auto positioned = [&](uint32_t offset) {
            /* A cluster can have a text offset without a layout rectangle. */
            glyph.fGraphemeLayoutBounds = SkRect::MakeLTRB(1, 1, 0, 0);
            return paragraph.getGlyphInfoAtUTF16Offset(offset, &glyph) &&
                   glyph.fGraphemeLayoutBounds.isSorted();
        };
        bool leading = positioned(at);
        if (leading || (at && positioned(at - 1))) {
            if (glyph.fIsEllipsis)
                return SkRect::MakeEmpty();
            const SkRect &r = glyph.fGraphemeLayoutBounds;
            float x = leading == (glyph.fDirection == TextDirection::kLtr) ? r.left() : r.right();
            return SkRect::MakeXYWH(x, r.top(), thickness, std::max(r.height(), thickness));
        }
        if (at)
            return SkRect::MakeEmpty();
        LineMetrics line;
        float x = paragraph.getLineMetricsAt(0, &line) ? static_cast<float>(line.fLeft) : 0;
        return SkRect::MakeXYWH(x, 0, thickness, std::max(font_size, paragraph.getHeight()));
    }
    static gb_cursor_rect local_rect(SkCanvas *canvas, SkRect r, float x, float y, double scale)
    {
        if (r.isEmpty() || !r.isFinite())
            return {};
        r.offset(x, y);
        auto clip = SkRect::Make(canvas->getDeviceClipBounds());
        if (!r.intersect(clip))
            return {};
        double l = std::floor(r.left() / scale), t = std::floor(r.top() / scale);
        double right = std::ceil(r.right() / scale), bottom = std::ceil(r.bottom() / scale);
        if (l < INT32_MIN || t < INT32_MIN || right > INT32_MAX || bottom > INT32_MAX ||
            right - l > INT32_MAX || bottom - t > INT32_MAX)
            return {};
        return {static_cast<int32_t>(l), static_cast<int32_t>(t), static_cast<int32_t>(right - l),
                static_cast<int32_t>(bottom - t)};
    }
    void decorate(Paragraph &paragraph, SkCanvas *canvas, float x, float y, double scale,
                  uint32_t color, float font_size)
    {
        float thickness = std::max(1.f, static_cast<float>(scale));
        uint32_t origin = prefix16;
        frame->base =
            local_rect(canvas, caret(paragraph, origin, thickness, font_size), x, y, scale);
        for (size_t i = 0; i < layers.size(); ++i) {
            const auto &l = layers[i];
            uint32_t start = 0;
            for (uint32_t k = 0; k < l.count; ++k) {
                const uint8_t *run = l.runs + k * GB_PREEDIT_RUN;
                uint32_t end = gb_get_u32(run + 4), mask = gb_get_u32(run + 8);
                for (auto box :
                     paragraph.getRectsForRange(origin + start, origin + end, RectHeightStyle::kMax,
                                                RectWidthStyle::kTight)) {
                    auto r = box.rect;
                    r.offset(x, y);
                    SkPaint paint;
                    paint.setAntiAlias(true);
                    if (mask & (GB_PREEDIT_SELECTION | GB_PREEDIT_CURSOR_RANGE)) {
                        paint.setColor(SkColorSetA(color, 64));
                        canvas->drawRect(r, paint);
                    }
                    paint.setColor(mask & GB_PREEDIT_ERROR      ? 0xffdc4545
                                   : mask & GB_PREEDIT_SPELLING ? 0xffe58c34
                                                                : color);
                    paint.setStrokeWidth(thickness);
                    if (mask & (GB_PREEDIT_PREFIX | GB_PREEDIT_SUFFIX | GB_PREEDIT_PREDICTION)) {
                        SkScalar intervals[] = {
                            thickness * (mask & GB_PREEDIT_PREDICTION ? 4.f : 1.f), 2 * thickness};
                        paint.setPathEffect(SkDashPathEffect::Make(intervals, 0));
                    }
                    float line = r.bottom() - thickness * .5f;
                    canvas->drawLine(r.left(), line, r.right(), line, paint);
                    if (mask & (GB_PREEDIT_ERROR | GB_PREEDIT_SPELLING | GB_PREEDIT_SUFFIX))
                        canvas->drawLine(r.left(), line - 2 * thickness, r.right(),
                                         line - 2 * thickness, paint);
                }
                start = end;
            }
            SkRect position =
                caret(paragraph, origin + (l.end16 < 0 ? 0u : static_cast<uint32_t>(l.end16)),
                      thickness, font_size);
            auto rect = local_rect(canvas, position, x, y, scale);
            gb_cursor_rect_write(frame->positions + i * 24 + 8, rect);
            if (l.end16 >= 0 && !position.isEmpty()) {
                SkPaint pen;
                pen.setColor(color);
                position.offset(x, y);
                canvas->drawRect(position, pen);
            }
            origin += start;
        }
    }
};
