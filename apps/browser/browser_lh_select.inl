/* browser_lh_select.inl -- elements, forms, anchors, find, text selection.
   Part of browser_lh.cpp, which includes it once, inside its namespace. */

/* ----------------------------------------------------- DOM walkers & forms */

static void scan_dom_forms(BrowserLH *lh, const litehtml::element::ptr &el, int cur_form, int depth)
{
    if (!el || depth > 96) {
        return;
    }

    const char *tag = el->get_tagName();
    if (tag && tag[0]) {
        if (bnet_str_ieq(tag, "form")) {
            FormInfo fi;
            const char *act = el->get_attr("action"), *meth = el->get_attr("method");
            fi.action = act ? act : "";
            fi.is_post = (meth && bnet_str_ieq(meth, "post")) ? 1 : 0;
            fi.el = el;
            cur_form = (int)lh->forms.size();
            lh->forms.push_back(fi);
        } else if (bnet_str_ieq(tag, "input")) {
            CtrlInfo ci;
            ci.form_idx = cur_form;
            const char *tp = el->get_attr("type", "text");
            const char *nm = el->get_attr("name", ""), *vl = el->get_attr("value", "");
            const char *ph = el->get_attr("placeholder", "");
            ci.name = nm ? nm : "";
            ci.value = vl ? vl : "";
            ci.placeholder = ph ? ph : "";
            ci.el = el;

            if (bnet_str_ieq(tp, "hidden")) {
                ci.kind = CTRL_HIDDEN;
            } else if (bnet_str_ieq(tp, "password")) {
                ci.kind = CTRL_PASSWORD;
            } else if (bnet_str_ieq(tp, "checkbox") || bnet_str_ieq(tp, "radio")) {
                ci.kind = CTRL_CHECKBOX;
                ci.checked = (el->get_attr("checked") != nullptr) ? 1 : 0;
            } else if (bnet_str_ieq(tp, "submit")) {
                ci.kind = CTRL_SUBMIT;

                if (ci.value.empty()) {
                    ci.value = "Submit";
                }
            } else if (bnet_str_ieq(tp, "button") || bnet_str_ieq(tp, "reset")) {
                ci.kind = CTRL_BUTTON;

                if (ci.value.empty()) {
                    ci.value = bnet_str_ieq(tp, "reset") ? "Reset" : "Button";
                }
            } else {
                ci.kind = CTRL_TEXT;
            }

            ci.cursor = (int)ci.value.size();
            lh->ctrls.push_back(ci);
        } else if (bnet_str_ieq(tag, "textarea")) {
            CtrlInfo ci;
            ci.form_idx = cur_form;
            ci.kind = CTRL_TEXTAREA;
            const char *nm = el->get_attr("name", ""), *ph = el->get_attr("placeholder", "");
            ci.name = nm ? nm : "";
            ci.placeholder = ph ? ph : "";
            litehtml::string txt;
            el->get_text(txt);
            ci.value = txt;
            ci.cursor = (int)ci.value.size();
            ci.el = el;
            lh->ctrls.push_back(ci);
            return;
        } else if (bnet_str_ieq(tag, "select")) {
            CtrlInfo ci;
            ci.form_idx = cur_form;
            ci.kind = CTRL_SELECT;
            const char *nm = el->get_attr("name", "");
            ci.name = nm ? nm : "";
            ci.el = el;
            bool got_first = false;
            for (const auto &ch : el->children()) {
                const char *ct = ch ? ch->get_tagName() : nullptr;
                if (ct && bnet_str_ieq(ct, "option")) {
                    bool is_sel = (ch->get_attr("selected") != nullptr);
                    if (!got_first || is_sel) {
                        litehtml::string otxt;
                        ch->get_text(otxt);
                        const char *ov = ch->get_attr("value");
                        ci.placeholder = trim_ws(otxt.c_str());
                        ci.value = (ov && ov[0]) ? std::string(ov) : ci.placeholder;
                        got_first = true;

                        if (is_sel) {
                            break;
                        }
                    }
                }
            }
            lh->ctrls.push_back(ci);
            return;
        } else if (bnet_str_ieq(tag, "button")) {
            CtrlInfo ci;
            ci.form_idx = cur_form;
            const char *tp = el->get_attr("type");
            ci.kind = (tp && (bnet_str_ieq(tp, "button") || bnet_str_ieq(tp, "reset")))
                          ? CTRL_BUTTON
                          : ((cur_form >= 0) ? CTRL_SUBMIT : CTRL_BUTTON);
            const char *nm = el->get_attr("name", ""), *vl = el->get_attr("value", "");
            ci.name = nm ? nm : "";
            ci.value = vl ? vl : "";
            ci.is_button_tag = true;
            ci.el = el;
            lh->ctrls.push_back(ci);
        }
    }

    for (const auto &ch : el->children()) {
        scan_dom_forms(lh, ch, cur_form, depth + 1);
    }
}

static bool style_has_zero_opacity(const char *st)
{
    if (!st || !st[0]) {
        return false;
    }

    for (const char *p = st; *p; p++) {
        if ((p[0] == 'o' || p[0] == 'O') && bnet_str_iprefix(p, "opacity")) {
            const char *q = p + 7;
            while (*q == ' ' || *q == '\t') {
                q++;
            }

            if (*q != ':') {
                continue;
            }

            q++;
            while (*q == ' ' || *q == '\t') {
                q++;
            }

            if (*q == '0') {
                const char *r = q + 1;
                if (*r == '.') {
                    r++;
                    while (*r == '0') {
                        r++;
                    }
                }

                if (*r == 0 || *r == ';' || *r == ' ' || *r == '\t' || *r == '!') {
                    return true;
                }
            }
        }
    }
    return false;
}

static bool ctrl_is_visually_hidden(const litehtml::element::ptr &el, int kind)
{
    if (el->css().get_display() == litehtml::display_none) {
        return true;
    }

    if (el->css().get_visibility() != litehtml::visibility_visible) {
        return true;
    }

    if (style_has_zero_opacity(el->get_attr("style"))) {
        return true;
    }

    const char *cls = el->get_attr("class");
    if (cls && cls[0]) {
        if (str_icontains_local(cls, "visually-hidden") || str_icontains_local(cls, "sr-only") ||
            str_icontains_local(cls, "screen-reader")) {
            return true;
        }

        if (kind == CTRL_CHECKBOX && (str_icontains_local(cls, "dropdown-checkbox") ||
                                      str_icontains_local(cls, "cdx-checkbox__input"))) {
            return true;
        }
    }

    return false;
}

static int color_luma(COLORREF c)
{
    return (int)GetRValue(c) * 299 + (int)GetGValue(c) * 587 + (int)GetBValue(c) * 114;
}

static void paint_form_controls(BrowserLH *lh, HDC dc, int top_y, int view_h, int scroll_x,
                                int scroll_y, int focus_ctrl, COLORREF vp_bg)
{
    if (lh->ctrls.empty()) {
        return;
    }

    HFONT uif = lh->get_ui_font();
    bool page_light = (color_luma(vp_bg) >= 128000);
    COLORREF c_bg = page_light ? RGB(255, 255, 255) : C_MANTLE;
    COLORREF c_btn_bg = page_light ? RGB(238, 240, 244) : C_SURFACE0;
    COLORREF c_fg = page_light ? RGB(30, 32, 48) : C_TEXT;
    COLORREF c_muted = page_light ? RGB(118, 122, 138) : C_OVERLAY1;
    COLORREF c_bord = page_light ? RGB(180, 186, 200) : C_SURFACE2;
    COLORREF c_accent = page_light ? RGB(30, 102, 245) : C_BLUE;
    int vy0 = top_y, vy1 = top_y + view_h;

    for (size_t i = 0; i < lh->ctrls.size(); i++) {
        const CtrlInfo &c = lh->ctrls[i];

        if (c.kind == CTRL_HIDDEN || c.is_button_tag) {
            continue;
        }

        auto el = c.el.lock();
        if (!el || ctrl_is_visually_hidden(el, c.kind)) {
            continue;
        }

        litehtml::position p = el->get_placement();

        if (p.width <= 1 || p.height <= 1) {
            continue;
        }

        int sx = p.x - scroll_x, sy = p.y + top_y - scroll_y, sw = p.width, sh = p.height;
        if (sy + sh <= vy0 || sy >= vy1 || sx + sw <= 0 || sx >= lh->bb_w) {
            continue;
        }

        bool focused = ((int)i == focus_ctrl);

        litehtml::web_color css_bg = el->css().get_bg().m_color;
        litehtml::web_color css_fg = el->css().get_color();
        const litehtml::borders &cbd = el->css().get_borders();
        bool has_css_border = (cbd.top.width > 0 && cbd.top.color.alpha > 0 &&
                               cbd.top.style != litehtml::border_style_none &&
                               cbd.top.style != litehtml::border_style_hidden);

        if (c.kind == CTRL_TEXT || c.kind == CTRL_PASSWORD || c.kind == CTRL_TEXTAREA ||
            c.kind == CTRL_SELECT) {
            COLORREF eff_bg =
                (css_bg.alpha == 255) ? RGB(css_bg.red, css_bg.green, css_bg.blue) : c_bg;
            COLORREF eff_fg = c_fg;

            if (css_bg.alpha == 255) {
                bool box_light = (color_luma(eff_bg) >= 128000);
                COLORREF cand = RGB(css_fg.red, css_fg.green, css_fg.blue);
                int diff = std::abs(color_luma(eff_bg) - color_luma(cand));
                eff_fg = (css_fg.alpha > 0 && diff >= 45000)
                             ? cand
                             : (box_light ? RGB(24, 26, 36) : RGB(236, 240, 248));
            }

            if (css_bg.alpha == 255 && has_css_border && !focused) {
                /* Page already styled input background and border; only draw text/caret. */
            } else {
                HBRUSH bg_br = lh->gdi.get_brush(eff_bg);

                HPEN bd_pen = lh->gdi.get_pen(focused ? c_accent : c_bord, focused ? 2 : 1);
                if (bg_br && bd_pen) {
                    HGDIOBJ ob = SelectObject(dc, bg_br), op = SelectObject(dc, bd_pen);
                    RoundRect(dc, sx, sy, sx + sw, sy + sh, 6, 6);
                    SelectObject(dc, op);
                    SelectObject(dc, ob);
                }
            }

            std::string disp;
            bool is_ph = false;

            if (c.kind == CTRL_SELECT) {
                disp = !c.placeholder.empty() ? c.placeholder : c.value;
            } else if (c.value.empty()) {
                disp = c.placeholder;
                is_ph = true;
            } else if (c.kind == CTRL_PASSWORD) {
                disp.assign(c.value.size(), '*');
            } else {
                disp = c.value;
            }

            std::string l1;
            utf8_to_latin1(disp.c_str(), l1);
            int pad_x = 6, inner_w = sw - pad_x * 2 - (c.kind == CTRL_SELECT ? 14 : 0);
            int ty = sy + (c.kind == CTRL_TEXTAREA ? 4 : (std::max)(2, (sh - lh->ui_font_h) / 2));

            int sv = SaveDC(dc);
            if (sv) {
                IntersectClipRect(dc, sx + 2, sy + 2, sx + sw - 2, sy + sh - 2);
            }

            HGDIOBJ old_f = uif ? SelectObject(dc, uif) : NULL;
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, is_ph ? c_muted : eff_fg);

            int scroll_px = 0, caret_px = 0;

            if (focused && !is_ph && c.kind != CTRL_SELECT) {
                int cur_n = (std::max)(0, (std::min)(c.cursor, (int)l1.size()));
                SIZE sz = {0, 0};

                if (cur_n > 0) {
                    GetTextExtentPoint32A(dc, l1.c_str(), cur_n, &sz);
                }

                caret_px = (int)sz.cx;
                if (inner_w > 4 && caret_px > inner_w - 2) {
                    scroll_px = caret_px - (inner_w - 2);
                }

                int anc_n = (std::max)(0, (std::min)(c.anchor, (int)l1.size()));
                if (anc_n != cur_n) {
                    int slo = (std::min)(cur_n, anc_n), shi = (std::max)(cur_n, anc_n);
                    SIZE s0 = {0, 0}, s1 = {0, 0};

                    if (slo > 0) {
                        GetTextExtentPoint32A(dc, l1.c_str(), slo, &s0);
                    }

                    if (shi > 0) {
                        GetTextExtentPoint32A(dc, l1.c_str(), shi, &s1);
                    }

                    HBRUSH sbr = lh->gdi.get_brush(page_light ? RGB(196, 218, 252) : C_SURFACE1);
                    if (sbr) {
                        RECT sr = {sx + pad_x + (int)s0.cx - scroll_px, ty,
                                   sx + pad_x + (int)s1.cx - scroll_px, ty + lh->ui_font_h};
                        FillRect(dc, &sr, sbr);
                    }
                }
            }

            if (!l1.empty()) {
                TextOutA(dc, sx + pad_x - scroll_px, ty, l1.c_str(), (int)l1.size());
            }

            if (focused && c.kind != CTRL_SELECT) {
                int cx = sx + pad_x + caret_px - scroll_px;

                HBRUSH cbr = lh->gdi.get_brush(c_accent);
                if (cbr) {
                    RECT cr = {cx, ty, cx + 2, ty + lh->ui_font_h};
                    FillRect(dc, &cr, cbr);
                }
            }

            if (c.kind == CTRL_SELECT) {
                SetTextColor(dc, c_muted);
                TextOutA(dc, sx + sw - 14, ty, "v", 1);
            }

            if (old_f) {
                SelectObject(dc, old_f);
            }

            if (sv) {
                RestoreDC(dc, sv);
            }
        } else if (c.kind == CTRL_CHECKBOX) {
            int sz = (std::max)(12, (std::min)(16, (std::min)(sw, sh)));
            int bx = sx + (sw - sz) / 2, by = sy + (sh - sz) / 2;
            HBRUSH bg_br = lh->gdi.get_brush(c.checked ? c_accent : c_bg);

            HPEN bd_pen = lh->gdi.get_pen(c.checked ? c_accent : c_bord, 1);
            if (bg_br && bd_pen) {
                HGDIOBJ ob = SelectObject(dc, bg_br), op = SelectObject(dc, bd_pen);
                RoundRect(dc, bx, by, bx + sz, by + sz, 4, 4);
                SelectObject(dc, op);
                SelectObject(dc, ob);
            }

            if (c.checked) {
                HBRUSH chk = lh->gdi.get_brush(page_light ? RGB(255, 255, 255) : C_CRUST);
                if (chk) {
                    RECT inner = {bx + 4, by + 4, bx + sz - 4, by + sz - 4};
                    FillRect(dc, &inner, chk);
                }
            }
        } else if (c.kind == CTRL_SUBMIT || c.kind == CTRL_BUTTON) {
            bool styled_bg = (css_bg.alpha > 0);
            COLORREF btn_fg = c_fg;

            if (!styled_bg) {
                HBRUSH bg_br = lh->gdi.get_brush(c_btn_bg);

                HPEN bd_pen = lh->gdi.get_pen(focused ? c_accent : c_bord, 1);
                if (bg_br && bd_pen) {
                    HGDIOBJ ob = SelectObject(dc, bg_br), op = SelectObject(dc, bd_pen);
                    RoundRect(dc, sx, sy, sx + sw, sy + sh, 6, 6);
                    SelectObject(dc, op);
                    SelectObject(dc, ob);
                }
            } else {
                COLORREF bcol = RGB(css_bg.red, css_bg.green, css_bg.blue);
                COLORREF cand = RGB(css_fg.red, css_fg.green, css_fg.blue);
                int diff = std::abs(color_luma(bcol) - color_luma(cand));
                btn_fg = (css_fg.alpha > 0 && diff >= 40000)
                             ? cand
                             : (color_luma(bcol) >= 128000 ? RGB(24, 26, 36) : RGB(255, 255, 255));

                if (focused) {
                    HPEN bd_pen = lh->gdi.get_pen(c_accent, 2);
                    if (bd_pen) {
                        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
                        HGDIOBJ op = SelectObject(dc, bd_pen);
                        RoundRect(dc, sx, sy, sx + sw, sy + sh, 6, 6);
                        SelectObject(dc, op);
                        SelectObject(dc, ob);
                    }
                }
            }

            std::string l1;
            utf8_to_latin1(c.value.c_str(), l1);

            if (!l1.empty()) {
                int sv = SaveDC(dc);
                if (sv) {
                    IntersectClipRect(dc, sx + 2, sy + 2, sx + sw - 2, sy + sh - 2);
                }

                HGDIOBJ old_f = uif ? SelectObject(dc, uif) : NULL;
                SIZE sz = {0, 0};
                GetTextExtentPoint32A(dc, l1.c_str(), (int)l1.size(), &sz);
                int tx = sx + (std::max)(4, (sw - (int)sz.cx) / 2);
                int ty = sy + (std::max)(2, (sh - lh->ui_font_h) / 2);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, btn_fg);
                TextOutA(dc, tx, ty, l1.c_str(), (int)l1.size());

                if (old_f) {
                    SelectObject(dc, old_f);
                }

                if (sv) {
                    RestoreDC(dc, sv);
                }
            }
        }
    }
}

/* ------------------------------------------- anchor, find & text extraction */

static int find_anchor_dfs(const litehtml::element::ptr &el, const char *name, int depth)
{
    if (!el || depth > 96 || el->css().get_display() == litehtml::display_none) {
        return -1;
    }

    const char *id = el->get_attr("id");
    if (id && id[0] && bnet_str_ieq(id, name)) {
        return el->get_placement().y;
    }

    const char *tag = el->get_tagName();
    if (tag && bnet_str_ieq(tag, "a")) {
        const char *aname = el->get_attr("name");
        if (aname && aname[0] && bnet_str_ieq(aname, name)) {
            return el->get_placement().y;
        }
    }

    for (const auto &ch : el->children()) {
        int y = find_anchor_dfs(ch, name, depth + 1);
        if (y >= 0) {
            return y;
        }
    }
    return -1;
}

struct TextChunk {
    size_t off, len;
    litehtml::position pos;
};

static void flush_find_group(const std::string &line, const std::vector<TextChunk> &chunks,
                             const std::string &q_lo, std::vector<FindMatch> &out)
{
    if (line.empty() || q_lo.empty()) {
        return;
    }

    std::string lo(line.size(), '\0');
    for (size_t i = 0; i < line.size(); i++) {
        lo[i] = ascii_lo(line[i]);
    }

    size_t pos = 0;
    while ((pos = lo.find(q_lo, pos)) != std::string::npos) {
        size_t end = pos + q_lo.size();
        FindMatch fm;
        fm.y = -1;
        for (size_t i = 0; i < chunks.size(); i++) {
            const TextChunk &ck = chunks[i];

            if (ck.off + ck.len <= pos || ck.off >= end) {
                continue;
            }

            if (ck.pos.width <= 0 || ck.pos.height <= 0) {
                continue;
            }

            size_t o0 = (std::max)(pos, ck.off) - ck.off;
            size_t o1 = (std::min)(end, ck.off + ck.len) - ck.off;
            litehtml::position box = ck.pos;

            if (ck.len > 0 && (o0 > 0 || o1 < ck.len)) {
                int x0 = ck.pos.x + (int)((size_t)ck.pos.width * o0 / ck.len);
                int x1 = ck.pos.x + (int)((size_t)ck.pos.width * o1 / ck.len);
                box.x = x0;
                box.width = (std::max)(4, x1 - x0);
            }

            if (fm.y < 0) {
                fm.y = box.y;
            }

            fm.boxes.push_back(box);
        }

        if (fm.y >= 0 && !fm.boxes.empty()) {
            out.push_back(fm);
        }

        pos = end;
    }
}

static bool is_block_break_tag(const litehtml::element::ptr &el)
{
    if (!el) {
        return false;
    }

    if (el->is_break()) {
        return true;
    }

    litehtml::style_display d = el->css().get_display();
    return d == litehtml::display_block || d == litehtml::display_list_item ||
           d == litehtml::display_table || d == litehtml::display_table_row ||
           d == litehtml::display_table_cell || d == litehtml::display_flex;
}

static void collect_find_dfs(const litehtml::element::ptr &el, const std::string &q_lo,
                             std::string &line, std::vector<TextChunk> &chunks,
                             std::vector<FindMatch> &out, int depth)
{
    if (!el || depth > 96 || el->css().get_display() == litehtml::display_none) {
        return;
    }

    bool blk = is_block_break_tag(el);
    if (blk) {
        flush_find_group(line, chunks, q_lo, out);
        line.clear();
        chunks.clear();
    }

    if (el->is_text() || el->is_space()) {
        litehtml::string txt;
        el->get_text(txt);

        if (!txt.empty()) {
            TextChunk ck;
            ck.off = line.size();

            if (el->is_white_space()) {
                line.push_back(' ');
                ck.len = 1;
            } else {
                line += txt;
                ck.len = txt.size();
            }

            ck.pos = el->get_placement();
            chunks.push_back(ck);
        }

        return;
    }

    for (const auto &ch : el->children()) {
        collect_find_dfs(ch, q_lo, line, chunks, out, depth + 1);
    }

    if (blk) {
        flush_find_group(line, chunks, q_lo, out);
        line.clear();
        chunks.clear();
    }
}

static void recompute_find_matches(BrowserLH *lh, const char *query)
{
    lh->find_matches.clear();
    lh->find_query = query ? query : "";
    lh->find_dirty = false;

    if (!lh->doc || !lh->doc->root() || lh->find_query.empty()) {
        return;
    }

    std::string q_lo(lh->find_query.size(), '\0');
    for (size_t i = 0; i < lh->find_query.size(); i++) {
        q_lo[i] = ascii_lo(lh->find_query[i]);
    }

    std::string line;
    std::vector<TextChunk> chunks;
    collect_find_dfs(lh->doc->root(), q_lo, line, chunks, lh->find_matches, 0);
    flush_find_group(line, chunks, q_lo, lh->find_matches);
}

/* ------------------------------------------- text selection */

static void sel_collect(litehtml::document_container *cont, const litehtml::element::ptr &el,
                        bool visible, std::string &sep, std::vector<SelChunk> &out,
                        std::vector<SelBlock> &blocks, int depth)
{
    litehtml::style_display d = el->css().get_display();

    if (depth > 128 || d == litehtml::display_none) {
        return;
    }

    if (el->is_break()) {
        sep.push_back('\n');
        return;
    }

    if (el->is_text() || el->is_space()) {
        bool white = el->is_white_space();
        if (!visible || (white && (!sep.empty() || out.empty()))) {
            return;
        }

        litehtml::string txt;
        SelChunk c;

        if (white) {
            c.text = " ";
        } else {
            el->get_text(txt);
            cont->transform_text(txt, el->css().get_text_transform());
            utf8_to_latin1(txt.c_str(), c.text);
        }

        c.pos = el->get_placement();
        if (c.text.empty() || (!white && (c.pos.width <= 0 || c.pos.height <= 0))) {
            return;
        }

        const PetraFont *pf = (const PetraFont *)el->css().get_font();
        c.cf = pf ? pf->cf : nullptr;
        c.drawn = !white ||
                  (c.pos.y == out.back().pos.y && std::abs(c.pos.x - out.back().pos.right()) <= 1);
        c.sep.swap(sep);
        out.push_back(std::move(c));
        return;
    }

    bool cell = d == litehtml::display_table_cell,
         row = d == litehtml::display_table_row || d == litehtml::display_table;
    auto boundary = [&]() {
        if (cell) {
            if (sep.empty()) {
                sep = "\t";
            }
        } else if (row) {
            if (sep.find('\n') == std::string::npos) {
                sep = "\n";
            }
        } else if (is_block_break_tag(el) && sep.empty()) {
            sep = "\n";
        }
    };
    size_t first = out.size(), block = blocks.size();

    if (is_block_break_tag(el)) {
        blocks.push_back({el->get_placement(), first, first});
    }

    visible = el->css().get_visibility() == litehtml::visibility_visible;
    boundary();
    for (const auto &ch : el->children()) {
        if (ch) {
            sel_collect(cont, ch, visible, sep, out, blocks, depth + 1);
        }
    }
    boundary();

    if (out.size() == first) {
        blocks.resize(block);
    } else if (is_block_break_tag(el)) {
        blocks[block].last = out.size();
    }
}

/* Horizontal distance from the left edge of c to its character off. */
static int sel_chunk_x(const SelChunk &c, size_t off)
{
    if (off == 0) {
        return 0;
    }

    if (off >= c.text.size()) {
        return c.pos.width;
    }

    int w = 0;

    if (c.cf && c.cf->widths_ok) {
        for (size_t i = 0; i < off; i++) {
            w += c.cf->char_w[(unsigned char)c.text[i]];
        }
    } else {
        w = font_measure_text_fallback(c.cf, c.text.substr(0, off));
    }

    return (std::min)(w, (int)std::lround(c.pos.width));
}

/* Updates the chunks after a layout. The selection stays if its ends still are the same words. */
static void sel_update(BrowserLH *lh)
{
    if (!lh->sel_dirty) {
        return;
    }

    std::vector<SelChunk> chunks;
    std::string sep;
    lh->sel_blocks.clear();

    if (lh->doc && lh->doc->root()) {
        sel_collect(lh->container.get(), lh->doc->root(), true, sep, chunks, lh->sel_blocks, 0);
    }

    if (lh->sel_on && (chunks.size() != lh->sel_chunks.size() ||
                       chunks[lh->sel_a.chunk].text != lh->sel_chunks[lh->sel_a.chunk].text ||
                       chunks[lh->sel_b.chunk].text != lh->sel_chunks[lh->sel_b.chunk].text)) {
        lh->sel_on = false;
    }

    lh->sel_chunks.swap(chunks);
    lh->sel_dirty = false;
}

/* Finds the character position nearest to a point. Only the text of the innermost block
 * under the point is considered: next to a short line of a column the position
 * is the end of that line, not a word of the next column. Returns 1 if the point is on text. */
static int sel_hit(BrowserLH *lh, int x, int y, SelPos &out)
{
    sel_update(lh);
    const std::vector<SelChunk> &cs = lh->sel_chunks;

    if (cs.empty()) {
        return -1;
    }

    size_t lo = 0, hi = cs.size();
    for (const SelBlock &b : lh->sel_blocks) {
        if (b.box.is_point_inside(x, y)) {
            lo = b.first;
            hi = b.last;
        }
    }
    /* Up to 4 pixels above or below a word count as its line: words of one line can differ in
     * height. */
    size_t best = lo;
    int b_far = 0, b_dx = 0, b_dy = 0;
    bool any = false;
    for (size_t i = lo; i < hi; i++) {
        const litehtml::position &p = cs[i].pos;

        if (!cs[i].drawn) {
            continue;
        }

        int dx = x < p.x ? p.x - x : (x >= p.right() ? x - p.right() + 1 : 0);
        int dy = y < p.y ? p.y - y : (y >= p.bottom() ? y - p.bottom() + 1 : 0);

        int far_y = dy > 4 ? dy : 0;
        if (!any || far_y < b_far || (far_y == b_far && (dx < b_dx || (dx == b_dx && dy < b_dy)))) {
            any = true;
            best = i;
            b_far = far_y;
            b_dx = dx;
            b_dy = dy;
        }
    }
    const SelChunk &c = cs[best];
    int rel = x - c.pos.x;
    size_t off = 0;
    while (off < c.text.size() && (sel_chunk_x(c, off) + sel_chunk_x(c, off + 1)) / 2 < rel) {
        off++;
    }
    out.chunk = best;
    out.off = off;
    return any && b_dx == 0 && b_far == 0;
}

static bool sel_bounds(const BrowserLH *lh, SelPos &lo, SelPos &hi)
{
    if (!lh->sel_on) {
        return false;
    }

    lo = lh->sel_a;

    hi = lh->sel_b;
    if (hi.chunk < lo.chunk || (hi.chunk == lo.chunk && hi.off < lo.off)) {
        std::swap(lo, hi);
    }

    return lo.chunk != hi.chunk || lo.off != hi.off;
}

static void sel_paint(BrowserLH *lh, int dx, int dy, int vy0, int vy1)
{
    SelPos lo, hi;

    if (!lh->sel_on) {
        return;
    }

    sel_update(lh);

    if (!sel_bounds(lh, lo, hi)) {
        return;
    }

    for (size_t i = lo.chunk; i <= hi.chunk; i++) {
        const SelChunk &c = lh->sel_chunks[i];

        int y0 = c.pos.y + dy, y1 = y0 + c.pos.height;
        if (!c.drawn || y1 <= vy0 || y0 >= vy1) {
            continue;
        }

        int x0 = c.pos.x + dx + (i == lo.chunk ? sel_chunk_x(c, lo.off) : 0);
        int x1 = c.pos.x + dx + (i == hi.chunk ? sel_chunk_x(c, hi.off) : c.pos.width);
        lh->dib_fill_rect_alpha(x0, y0, x1, y1, 30, 110, 244, 90);
    }
}

/* The characters con_select_word_at() of the terminal treats as parts of a word, and letters above
 * ASCII. */
static bool sel_is_word(char ch)
{
    unsigned char c = (unsigned char)ch;
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c >= 0xC0 || std::strchr("_-.:\\/", ch) != nullptr;
}

static bool parse_html_bgcolor(const char *s, COLORREF &out)
{
    if (!s || !s[0]) {
        return false;
    }

    std::string t = trim_ws(s);

    if (t.empty()) {
        return false;
    }

    if (bnet_str_ieq(t.c_str(), "white")) {
        out = RGB(255, 255, 255);
        return true;
    }

    if (bnet_str_ieq(t.c_str(), "black")) {
        out = RGB(0, 0, 0);
        return true;
    }

    const char *p = t.c_str();
    if (*p == '#') {
        p++;
    }

    size_t len = std::strlen(p);
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }

        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }

        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }

        return -1;
    };

    if (len == 3) {
        int r = hex(p[0]), g = hex(p[1]), b = hex(p[2]);
        if (r >= 0 && g >= 0 && b >= 0) {
            out = RGB(r * 17, g * 17, b * 17);
            return true;
        }
    } else if (len == 6) {
        int r1 = hex(p[0]), r2 = hex(p[1]), g1 = hex(p[2]), g2 = hex(p[3]), b1 = hex(p[4]),
            b2 = hex(p[5]);
        if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0) {
            out = RGB((r1 << 4) | r2, (g1 << 4) | g2, (b1 << 4) | b2);
            return true;
        }
    }

    return false;
}

static std::string extract_svg_attr(const char *tag, size_t len, const char *name)
{
    size_t nl = std::strlen(name), p = 0;
    while (p < len && (unsigned char)tag[p] > ' ' && tag[p] != '>') {
        p++;
    }
    while (p < len) {
        while (p < len && (unsigned char)tag[p] <= ' ') {
            p++;
        }

        if (p >= len || tag[p] == '>' || tag[p] == '/') {
            break;
        }

        size_t k = p;
        while (p < len && (unsigned char)tag[p] > ' ' && tag[p] != '=' && tag[p] != '/' &&
               tag[p] != '>') {
            p++;
        }
        bool match = (p - k == nl) && _strnicmp(tag + k, name, nl) == 0;
        while (p < len && (unsigned char)tag[p] <= ' ') {
            p++;
        }

        if (p >= len || tag[p] != '=') {
            if (p == k) {
                p++;
            }

            continue;
        }

        p++;
        while (p < len && (unsigned char)tag[p] <= ' ') {
            p++;
        }
        char q = (p < len && (tag[p] == '"' || tag[p] == '\'')) ? tag[p++] : 0;
        size_t v = p;
        while (p < len && (q ? tag[p] != q : ((unsigned char)tag[p] > ' ' && tag[p] != '>'))) {
            p++;
        }

        if (match) {
            return std::string(tag + v, p - v);
        }

        if (q && p < len) {
            p++;
        }
    }
    return std::string();
}

static std::string extract_inline_svgs(const std::string &html, BrowserLH *lh)
{
    if (html.find("<svg") == std::string::npos && html.find("<SVG") == std::string::npos) {
        return html;
    }

    std::string out;
    out.reserve(html.size());
    const char *ink = lh->light_theme ? "#1e2030" : "#cdd6f4";
    size_t n = html.size(), i = 0;
    while (i < n) {
        size_t lt = html.find('<', i);
        if (lt == std::string::npos) {
            out.append(html, i, n - i);
            break;
        }

        out.append(html, i, lt - i);

        if (lt + 4 <= n && std::memcmp(html.data() + lt, "<!--", 4) == 0) {
            size_t ce = html.find("-->", lt + 4);
            size_t end = (ce == std::string::npos) ? n : ce + 3;
            out.append(html, lt, end - lt);
            i = end;
            continue;
        }

        /* Skip <script> and <style> contents verbatim */
        bool is_sc = (lt + 7 <= n && _strnicmp(html.data() + lt, "<script", 7) == 0 &&
                      ((unsigned char)html[lt + 7] <= ' ' || html[lt + 7] == '>'));

        bool is_st = (!is_sc && lt + 6 <= n && _strnicmp(html.data() + lt, "<style", 6) == 0 &&
                      ((unsigned char)html[lt + 6] <= ' ' || html[lt + 6] == '>'));
        if (is_sc || is_st) {
            const char *cl = is_sc ? "</script" : "</style";
            size_t clen = std::strlen(cl), p = lt + (is_sc ? 7 : 6);
            while (p < n) {
                size_t k = html.find('<', p);
                if (k == std::string::npos) {
                    p = n;
                    break;
                }

                if (k + clen < n && _strnicmp(html.data() + k, cl, clen) == 0) {
                    size_t gt = html.find('>', k + clen);
                    p = (gt == std::string::npos) ? n : gt + 1;
                    break;
                }

                p = k + 1;
            }
            out.append(html, lt, p - lt);
            i = p;
            continue;
        }

        if (lt + 4 < n && _strnicmp(html.data() + lt, "<svg", 4) == 0 &&
            ((unsigned char)html[lt + 4] <= ' ' || html[lt + 4] == '>' || html[lt + 4] == '/')) {
            /* Find matching </svg> supporting nested <svg> */
            size_t open_gt = lt + 4;
            char q = 0;
            while (open_gt < n) {
                char c = html[open_gt];

                if (q) {
                    if (c == q) {
                        q = 0;
                    }
                } else if (c == '"' || c == '\'') {
                    q = c;
                } else if (c == '>') {
                    break;
                }

                open_gt++;
            }

            if (open_gt >= n) {
                out.append(html, lt, n - lt);
                break;
            }

            size_t svg_end = open_gt + 1;

            if (!(open_gt > lt + 4 && html[open_gt - 1] == '/')) {
                int depth = 1;
                size_t p = open_gt + 1;
                while (p < n && depth > 0) {
                    size_t k = html.find('<', p);
                    if (k == std::string::npos) {
                        svg_end = n;
                        break;
                    }

                    if (k + 4 < n && _strnicmp(html.data() + k, "<svg", 4) == 0 &&
                        ((unsigned char)html[k + 4] <= ' ' || html[k + 4] == '>')) {
                        depth++;
                        p = k + 4;
                    } else if (k + 5 < n && _strnicmp(html.data() + k, "</svg", 5) == 0 &&
                               ((unsigned char)html[k + 5] <= ' ' || html[k + 5] == '>')) {
                        depth--;
                        size_t gt = html.find('>', k + 5);
                        p = (gt == std::string::npos) ? n : gt + 1;

                        if (depth == 0) {
                            svg_end = p;
                        }
                    } else {
                        p = k + 1;
                    }
                }
            }

            std::string svg_xml = html.substr(lt, svg_end - lt);
            std::string w_attr =
                extract_svg_attr(html.data() + lt + 1, open_gt - (lt + 1), "width");
            std::string h_attr =
                extract_svg_attr(html.data() + lt + 1, open_gt - (lt + 1), "height");
            std::string st_attr =
                extract_svg_attr(html.data() + lt + 1, open_gt - (lt + 1), "style");
            std::string cl_attr =
                extract_svg_attr(html.data() + lt + 1, open_gt - (lt + 1), "class");
            std::string id_attr = extract_svg_attr(html.data() + lt + 1, open_gt - (lt + 1), "id");

            /* Skip invisible sprite-sheet <svg> containers (display:none, 0x0, or defs/symbol-only)
             */
            bool is_sprite = (w_attr == "0" || h_attr == "0" ||
                              str_icontains_local(st_attr.c_str(), "display:none") ||
                              str_icontains_local(st_attr.c_str(), "display: none"));
            if (!is_sprite && lh->inline_svgs.size() < 48 && svg_xml.size() <= 256 * 1024) {
                /* Ensure xmlns and replace currentColor with theme ink */
                if (!str_icontains_local(svg_xml.c_str(), "xmlns=")) {
                    size_t ins = svg_xml.find('>');
                    if (ins != std::string::npos && ins > 4) {
                        svg_xml.insert(ins, " xmlns=\"http://www.w3.org/2000/svg\"");
                    }
                }

                for (size_t cp = 0; (cp = svg_xml.find("currentColor", cp)) != std::string::npos;) {
                    svg_xml.replace(cp, 12, ink);
                    cp += std::strlen(ink);
                }
                size_t sid = lh->inline_svgs.size();
                lh->inline_svgs.push_back(std::move(svg_xml));
                char tag_buf[64];
                std::snprintf(tag_buf, sizeof tag_buf, "<img src=\"petra-svg://%zu\"", sid);
                out += tag_buf;

                if (!w_attr.empty()) {
                    out += " width=\"";
                    out += w_attr;
                    out += "\"";
                }

                if (!h_attr.empty()) {
                    out += " height=\"";
                    out += h_attr;
                    out += "\"";
                }

                if (!id_attr.empty()) {
                    out += " id=\"";
                    out += id_attr;
                    out += "\"";
                }

                if (!cl_attr.empty()) {
                    out += " class=\"";
                    out += cl_attr;
                    out += "\"";
                }

                if (!st_attr.empty()) {
                    out += " style=\"";
                    out += st_attr;
                    out += "\"";
                }

                out += ">";
            }

            i = svg_end;
            continue;
        }

        out.push_back('<');
        i = lt + 1;
    }
    return out;
}

static void build_document(BrowserLH *lh, const char *html_cstr)
{
    lh->inline_svgs.clear();
    std::string processed =
        preprocess_html_inline_styles(html_cstr, lh->css_vars, lh->css_root_vars, lh->light_theme);
    processed = extract_inline_svgs(processed, lh);
    std::string master = build_master_css(lh->light_theme);
    lh->check_canceled();

    lh->doc = litehtml::document::createFromString(processed.c_str(), lh->container.get(),
                                                   master.c_str(), build_user_css());
    if (!lh->doc) {
        return;
    }

    if (lh->doc->root()) {
        scan_dom_forms(lh, lh->doc->root(), -1, 0);
    }

    lh->doc->render(lh->viewport_w);
}
