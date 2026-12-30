/* browser_lh_container.inl -- the litehtml document container: text, images, forms, drawing.
   Part of browser_lh.cpp, which includes it once, inside its namespace. */

class PetraContainer : public litehtml::document_container
{
    BrowserLH *m_lh;

    static bool is_mono_family(const char *face)
    {
        if (!face || !face[0]) {
            return false;
        }

        return str_icontains_local(face, "mono") || str_icontains_local(face, "consolas") ||
               str_icontains_local(face, "courier") || str_icontains_local(face, "menlo") ||
               str_icontains_local(face, "fira code") || str_icontains_local(face, "source code");
    }

    bool rect_visible(int l, int t, int r, int b) const
    {
        if (!m_lh->in_paint) {
            return true;
        }

        int vy0 = m_lh->paint_top_y - 64;
        int vy1 = m_lh->paint_top_y + m_lh->paint_view_h + 64;
        return !(b < vy0 || t > vy1 || r < -64 || l > m_lh->bb_w + 64);
    }

    void fill_solid_rect(HDC dc, int l, int t, int r, int b, COLORREF col)
    {
        if (r <= l || b <= t) {
            return;
        }

        if (m_lh->in_paint) {
            int cx0 = -64, cy0 = m_lh->paint_top_y - 64;
            int cx1 = m_lh->bb_w + 64, cy1 = m_lh->paint_top_y + m_lh->paint_view_h + 64;

            if (l < cx0) {
                l = cx0;
            }

            if (t < cy0) {
                t = cy0;
            }

            if (r > cx1) {
                r = cx1;
            }

            if (b > cy1) {
                b = cy1;
            }

            if (r <= l || b <= t) {
                return;
            }
        }

        HBRUSH br = m_lh->gdi.get_brush(col);
        if (!br) {
            return;
        }

        RECT rc = {l, t, r, b};
        FillRect(dc, &rc, br);
    }

    void fill_web_color(HDC dc, int l, int t, int r, int b, const litehtml::web_color &c)
    {
        if (c.alpha == 0 || r <= l || b <= t) {
            return;
        }

        if (c.alpha < 255) {
            m_lh->dib_fill_rect_alpha(l, t, r, b, c.red, c.green, c.blue, c.alpha);
        } else {
            fill_solid_rect(dc, l, t, r, b, RGB(c.red, c.green, c.blue));
        }
    }

    void draw_border_side(HDC dc, int l, int t, int r, int b, const litehtml::border &bd,
                          bool horizontal)
    {
        if (bd.width <= 0 || bd.style == litehtml::border_style_none ||
            bd.style == litehtml::border_style_hidden || bd.color.alpha == 0 || r <= l || b <= t) {
            return;
        }

        if (bd.style == litehtml::border_style_dotted ||
            bd.style == litehtml::border_style_dashed) {
            bool dot = (bd.style == litehtml::border_style_dotted);
            int bw = (int)std::lround(bd.width);
            int seg = dot ? (std::max)(2, bw) : (std::max)(6, bw * 3);
            int gap = dot ? seg : (std::max)(4, bw * 2);

            if (horizontal) {
                for (int x = l; x < r; x += seg + gap) {
                    fill_web_color(dc, x, t, (std::min)(r, x + seg), b, bd.color);
                }
            } else {
                for (int y = t; y < b; y += seg + gap) {
                    fill_web_color(dc, l, y, r, (std::min)(b, y + seg), bd.color);
                }
            }

            return;
        }

        fill_web_color(dc, l, t, r, b, bd.color);
    }

  public:
    explicit PetraContainer(BrowserLH *lh) : m_lh(lh) {}

    litehtml::uint_ptr create_font(const litehtml::font_description &descr,
                                   const litehtml::document *, litehtml::font_metrics *fm) override
    {
        double scale = (m_lh->zoom < 0) ? 0.85 : ((m_lh->zoom > 0) ? 1.25 : 1.0);
        double base_sz = (descr.size > 0.0f) ? (double)descr.size : 15.0;

        int px = (int)std::lround(base_sz * scale);
        if (px < 8) {
            px = 8;
        }

        if (px > 96) {
            px = 96;
        }

        const char *faceName = descr.family.c_str();
        bool mono = is_mono_family(faceName);
        bool italic = (descr.style == litehtml::font_style_italic);
        int ttf_face = bfont_select_face(faceName, descr.weight, italic ? 1 : 0);
        const CachedFont *cf =
            font_cache_get(px, descr.weight >= FW_SEMIBOLD, italic, mono, ttf_face);

        PetraFont *pf = new PetraFont();
        pf->cf = cf;
        pf->underline = (descr.decoration_line & litehtml::text_decoration_line_underline) ? 1 : 0;
        pf->linethrough =
            (descr.decoration_line & litehtml::text_decoration_line_line_through) ? 1 : 0;
        pf->overline = (descr.decoration_line & litehtml::text_decoration_line_overline) ? 1 : 0;

        if (fm) {
            fm->font_size = (litehtml::pixel_t)px;
            fm->height = (litehtml::pixel_t)(cf ? cf->height : (px + 3));
            fm->ascent = (litehtml::pixel_t)(cf ? cf->ascent : px);
            fm->descent = (litehtml::pixel_t)(cf ? cf->descent : 3);
            fm->x_height = (litehtml::pixel_t)(
                cf && cf->x_height > 0 ? cf->x_height : (std::max)(1, (int)fm->ascent * 2 / 3));
            fm->ch_width = (litehtml::pixel_t)(
                cf && cf->widths_ok && cf->char_w['0'] > 0 ? cf->char_w['0'] : (px * 3 / 5));
            fm->draw_spaces = true;
        }

        return (litehtml::uint_ptr)pf;
    }

    void delete_font(litehtml::uint_ptr hFont) override
    {
        PetraFont *pf = (PetraFont *)hFont;
        delete pf;
    }

    litehtml::pixel_t text_width(const char *text, litehtml::uint_ptr hFont) override
    {
        if (!text || !text[0]) {
            return 0;
        }

        m_lh->check_canceled();
        PetraFont *pf = (PetraFont *)hFont;

        const CachedFont *cf = pf ? pf->cf : nullptr;
        if (cf && cf->is_ttf) {
            return (litehtml::pixel_t)bfont_measure_utf8(cf->ttf_face, cf->px, text, -1);
        }

        std::string l1;
        utf8_to_latin1(text, l1);

        if (l1.empty()) {
            return 0;
        }

        if (cf && cf->widths_ok) {
            int sum = 0;
            for (size_t i = 0; i < l1.size(); i++) {
                sum += cf->char_w[(unsigned char)l1[i]];
            }

            if (sum > 0) {
                return (litehtml::pixel_t)sum;
            }
        }

        return (litehtml::pixel_t)font_measure_text_fallback(cf, l1);
    }

    void draw_text(litehtml::uint_ptr hdc, const char *text, litehtml::uint_ptr hFont,
                   litehtml::web_color color, const litehtml::position &pos) override
    {
        if (!hdc || !text || !text[0] || color.alpha == 0) {
            return;
        }

        PetraFont *pf = (PetraFont *)hFont;
        if (!pf || !pf->cf) {
            return;
        }

        int px_x = (int)std::lround(pos.x), px_y = (int)std::lround(pos.y);
        int est_h = pos.height > 0 ? (int)std::ceil(pos.height) : pf->cf->height;

        int est_w = pos.width > 0 ? (int)std::ceil(pos.width) : 4096;
        if (!rect_visible(px_x, px_y, px_x + est_w, px_y + est_h)) {
            return;
        }

        HDC dc = (HDC)hdc;
        COLORREF col = RGB(color.red, color.green, color.blue);

        if (pf->cf->is_ttf && m_lh->bb_px) {
            RECT clp = m_lh->cur_clip();
            bfont_draw_utf8_dib(m_lh->bb_px, m_lh->bb_w, m_lh->bb_h, px_x, px_y, &clp,
                                pf->cf->ttf_face, pf->cf->px, color.red, color.green, color.blue,
                                color.alpha, text, -1);
        } else if (pf->cf->hf) {
            std::string l1;
            utf8_to_latin1(text, l1);

            if (l1.empty()) {
                return;
            }

            HGDIOBJ old = SelectObject(dc, pf->cf->hf);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, col);
            TextOutA(dc, px_x, px_y, l1.c_str(), (int)l1.size());
            SelectObject(dc, old);
        }

        int w =
            pos.width > 0 ? (int)std::lround(pos.width) : (int)std::lround(text_width(text, hFont));
        if (w > 0) {
            if (pf->underline) {
                int uy = (std::min)(px_y + pf->cf->ascent + 1, (int)std::lround(pos.bottom()) - 1);
                fill_web_color(dc, px_x, uy, px_x + w, uy + 1, color);
            }

            if (pf->linethrough) {
                int ly = px_y + (pf->cf->ascent * 2) / 3;
                fill_web_color(dc, px_x, ly, px_x + w, ly + 1, color);
            }

            if (pf->overline) {
                fill_web_color(dc, px_x, px_y, px_x + w, px_y + 1, color);
            }
        }
    }

    litehtml::pixel_t pt_to_px(float pt) const override { return (pt * 96.0f) / 72.0f; }
    litehtml::pixel_t get_default_font_size() const override { return 15.0f; }
    const char *get_default_font_name() const override { return "Liberation Sans, sans-serif"; }

    void draw_list_marker(litehtml::uint_ptr hdc, const litehtml::list_marker &marker) override
    {
        if (!hdc) {
            return;
        }

        int mx = (int)std::lround(marker.pos.x), my = (int)std::lround(marker.pos.y);

        int mw = (int)std::lround(marker.pos.width), mh = (int)std::lround(marker.pos.height);
        if (!rect_visible(mx - 40, my, mx + (std::max)(mw, 32), my + (std::max)(mh, 32))) {
            return;
        }

        HDC dc = (HDC)hdc;

        if (!marker.image.empty()) {
            std::string resolved = m_lh->resolve_url(marker.image.c_str(), marker.baseurl);

            int idx = m_lh->find_image(resolved);
            if (idx >= 0 && m_lh->images[(size_t)idx].state == BLH_IMG_READY &&
                m_lh->images[(size_t)idx].px) {
                const ImgEntry &im = m_lh->images[(size_t)idx];
                m_lh->dib_blit_image(im, mx, my, mw > 0 ? mw : im.w, mh > 0 ? mh : im.h,
                                     m_lh->cur_clip());
                return;
            }
        }

        COLORREF col = RGB(marker.color.red, marker.color.green, marker.color.blue);
        switch (marker.marker_type) {
        case litehtml::list_style_type_none: break;
        case litehtml::list_style_type_disc: {
            int d = (std::max)(4, (std::min)(mw, mh));
            HGDIOBJ ob = SelectObject(dc, m_lh->gdi.get_brush(col));
            HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
            RoundRect(dc, mx, my, mx + d + 1, my + d + 1, d, d);
            SelectObject(dc, op);
            SelectObject(dc, ob);
            break;
        }
        case litehtml::list_style_type_circle: {
            int d = (std::max)(5, (std::min)(mw, mh));
            HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
            HGDIOBJ op = SelectObject(dc, m_lh->gdi.get_pen(col, 1));
            RoundRect(dc, mx, my, mx + d, my + d, d, d);
            SelectObject(dc, op);
            SelectObject(dc, ob);
            break;
        }
        case litehtml::list_style_type_square: {
            int d = (std::max)(4, (std::min)(mw, mh));
            fill_solid_rect(dc, mx, my, mx + d, my + d, col);
            break;
        }
        default: {
            std::string txt;
            char buf[32];
            switch (marker.marker_type) {
            case litehtml::list_style_type_decimal_leading_zero:
                std::snprintf(buf, sizeof buf, "%02d", marker.index);
                txt = buf;
                break;
            case litehtml::list_style_type_lower_alpha:
            case litehtml::list_style_type_lower_latin:
                txt = litehtml::num_cvt::to_latin_lower(marker.index);
                break;
            case litehtml::list_style_type_upper_alpha:
            case litehtml::list_style_type_upper_latin:
                txt = litehtml::num_cvt::to_latin_upper(marker.index);
                break;
            case litehtml::list_style_type_lower_roman:
                txt = litehtml::num_cvt::to_roman_lower(marker.index);
                break;
            case litehtml::list_style_type_upper_roman:
                txt = litehtml::num_cvt::to_roman_upper(marker.index);
                break;
            default:
                std::snprintf(buf, sizeof buf, "%d", marker.index);
                txt = buf;
                break;
            }
            txt += ".";

            if (marker.font) {
                int tw = text_width(txt.c_str(), marker.font);
                litehtml::position tpos = marker.pos;
                tpos.x = marker.pos.x + marker.pos.width - tw;
                tpos.width = tw;
                draw_text(hdc, txt.c_str(), marker.font, marker.color, tpos);
            }

            break;
        }
        }
    }

    /* redraw_on_ready: the picture does not change the layout (a background, or an <img>
     * whose width and height are both given). */
    void load_image(const char *src, const char *baseurl, bool redraw_on_ready) override
    {
        if (!src || !src[0]) {
            return;
        }

        std::string resolved = m_lh->resolve_url(src, baseurl);

        if (resolved.empty()) {
            return;
        }

        int known = m_lh->find_image(resolved);
        if (known >= 0) {
            if (!redraw_on_ready) {
                m_lh->images[(size_t)known].sizes_layout = true;
            }

            return;
        }

        if (m_lh->images.size() >= kMaxImagesPerPage) {
            return;
        }

        ImgEntry ent;
        ent.url = resolved;
        ent.state = BLH_IMG_PENDING;
        ent.sizes_layout = !redraw_on_ready;

        if (m_lh->known_sizes) {
            for (const ImgEntry &ki : m_lh->known_sizes->images) {
                if (ki.url == resolved) {
                    ent.w = ki.w;
                    ent.h = ki.h;
                    break;
                }
            }
        }

        if (bnet_str_iprefix(resolved.c_str(), "petra-svg://")) {
            size_t sid = (size_t)std::strtoul(resolved.c_str() + 12, nullptr, 10);
            ent.state = BLH_IMG_FAILED;

            if (sid < m_lh->inline_svgs.size() && !m_lh->inline_svgs[sid].empty()) {
                const std::string &svg = m_lh->inline_svgs[sid];

                if (bimg_decode_extra((const unsigned char *)svg.data(), svg.size(), ent.w, ent.h,
                                      &ent.w, &ent.h, &ent.alpha, &ent.px) &&
                    ent.px && ent.w > 0 && ent.h > 0) {
                    ent.state = BLH_IMG_READY;
                }
            }
        } else if (bnet_str_iprefix(resolved.c_str(), "data:")) {
            FetchOpts fo;
            std::memset(&fo, 0, sizeof fo);
            fo.max_body = 2 * 1024 * 1024;
            fo.no_meta_refresh = 1;
            FetchResult *r = bnet_fetch(resolved.c_str(), &fo);
            ent.state = BLH_IMG_FAILED;

            if (r && r->ok && r->body && r->body_len > 0) {
                DocImage di;
                std::memset(&di, 0, sizeof di);

                if (bdoc_decode_image_bytes((const unsigned char *)r->body, r->body_len, &di) &&
                    di.px && di.w > 0 && di.h > 0) {
                    ent.px = di.px;
                    ent.w = di.w;
                    ent.h = di.h;
                    ent.alpha = di.alpha;
                    ent.state = BLH_IMG_READY;
                    di.px = nullptr;
                }

                bdoc_free_image_pixels(&di);
            }

            bnet_free_result(r);
        }

        m_lh->images.push_back(ent);
    }

    void get_image_size(const char *src, const char *baseurl, litehtml::size &sz) override
    {
        sz.width = 0;
        sz.height = 0;

        if (!src || !src[0]) {
            return;
        }

        int idx = m_lh->find_image(m_lh->resolve_url(src, baseurl));
        if (idx >= 0) { /* 0 x 0 until the size is known */
            sz.width = m_lh->images[(size_t)idx].w;
            sz.height = m_lh->images[(size_t)idx].h;
        }
    }

    static void
    sample_gradient_stops(const std::vector<litehtml::background_layer::color_point> &pts, float t,
                          unsigned char &r, unsigned char &g, unsigned char &b, unsigned char &a)
    {
        if (pts.empty()) {
            r = g = b = a = 0;
            return;
        }

        if (t <= pts.front().offset || pts.size() == 1) {
            const auto &c = pts.front().color;
            r = c.red;
            g = c.green;
            b = c.blue;
            a = c.alpha;
            return;
        }

        if (t >= pts.back().offset) {
            const auto &c = pts.back().color;
            r = c.red;
            g = c.green;
            b = c.blue;
            a = c.alpha;
            return;
        }

        for (size_t i = 1; i < pts.size(); i++) {
            if (t <= pts[i].offset) {
                const auto &p0 = pts[i - 1], &p1 = pts[i];
                float span = p1.offset - p0.offset;

                float u = (span > 1e-6f) ? ((t - p0.offset) / span) : 0.0f;
                if (u < 0.0f) {
                    u = 0.0f;
                } else if (u > 1.0f) {
                    u = 1.0f;
                }

                r = (unsigned char)std::lround(p0.color.red + (p1.color.red - p0.color.red) * u);
                g = (unsigned char)std::lround(p0.color.green +
                                               (p1.color.green - p0.color.green) * u);
                b = (unsigned char)std::lround(p0.color.blue + (p1.color.blue - p0.color.blue) * u);
                a = (unsigned char)std::lround(p0.color.alpha +
                                               (p1.color.alpha - p0.color.alpha) * u);
                return;
            }
        }
        const auto &c = pts.back().color;
        r = c.red;
        g = c.green;
        b = c.blue;
        a = c.alpha;
    }

    RECT layer_box_rc(const litehtml::background_layer &layer) const
    {
        if (layer.is_root) {
            return m_lh->cur_clip();
        }

        RECT r = {(int)std::floor(layer.clip_box.left()), (int)std::floor(layer.clip_box.top()),
                  (int)std::ceil(layer.clip_box.right()), (int)std::ceil(layer.clip_box.bottom())};
        return r;
    }

    void draw_solid_fill(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                         const litehtml::web_color &color) override
    {
        if (!hdc || color.alpha == 0) {
            return;
        }

        HDC dc = (HDC)hdc;

        RECT box_rc = layer_box_rc(layer);
        if (!layer.is_root && !rect_visible(box_rc.left, box_rc.top, box_rc.right, box_rc.bottom)) {
            return;
        }

        if (box_rc.right <= box_rc.left || box_rc.bottom <= box_rc.top) {
            return;
        }

        int rx = (int)std::lround((std::max)(
            (std::max)(layer.border_radius.top_left_x, layer.border_radius.top_right_x),
            (std::max)(layer.border_radius.bottom_left_x, layer.border_radius.bottom_right_x)));
        int ry = (int)std::lround((std::max)(
            (std::max)(layer.border_radius.top_left_y, layer.border_radius.top_right_y),
            (std::max)(layer.border_radius.bottom_left_y, layer.border_radius.bottom_right_y)));
        bool safe_rr = (box_rc.left > -4096 && box_rc.top > -4096 && box_rc.right < 16384 &&
                        box_rc.bottom < 16384);

        if (color.alpha < 255) {
            m_lh->dib_fill_rect_alpha(box_rc.left, box_rc.top, box_rc.right, box_rc.bottom,
                                      color.red, color.green, color.blue, color.alpha);
        } else if (!layer.is_root && safe_rr && (rx > 0 || ry > 0)) {
            HBRUSH br = m_lh->gdi.get_brush(RGB(color.red, color.green, color.blue));
            if (br) {
                HGDIOBJ ob = SelectObject(dc, br);
                HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
                RoundRect(dc, box_rc.left, box_rc.top, box_rc.right + 1, box_rc.bottom + 1, rx * 2,
                          ry * 2);
                SelectObject(dc, op);
                SelectObject(dc, ob);
            }
        } else {
            fill_solid_rect(dc, box_rc.left, box_rc.top, box_rc.right, box_rc.bottom,
                            RGB(color.red, color.green, color.blue));
        }
    }

    void draw_image(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                    const std::string &url, const std::string &base_url) override
    {
        if (!hdc || url.empty()) {
            return;
        }

        RECT box_rc = layer_box_rc(layer);
        if (!layer.is_root && !rect_visible(box_rc.left, box_rc.top, box_rc.right, box_rc.bottom)) {
            return;
        }

        int idx = m_lh->find_image(m_lh->resolve_url(url.c_str(), base_url.c_str()));
        if (idx < 0 || m_lh->images[(size_t)idx].state != BLH_IMG_READY ||
            !m_lh->images[(size_t)idx].px) {
            return;
        }

        const ImgEntry &im = m_lh->images[(size_t)idx];
        int dw = layer.origin_box.width > 0 ? (int)std::lround(layer.origin_box.width) : im.w;

        int dh = layer.origin_box.height > 0 ? (int)std::lround(layer.origin_box.height) : im.h;
        if (dw <= 0 || dh <= 0) {
            return;
        }

        bool rx = (layer.repeat == litehtml::background_repeat_repeat ||
                   layer.repeat == litehtml::background_repeat_repeat_x);
        bool ry = (layer.repeat == litehtml::background_repeat_repeat ||
                   layer.repeat == litehtml::background_repeat_repeat_y);

        int sx = (int)std::lround(layer.origin_box.x), sy = (int)std::lround(layer.origin_box.y);
        if (rx && sx > box_rc.left) {
            sx -= ((sx - box_rc.left + dw - 1) / dw) * dw;
        }

        if (ry && sy > box_rc.top) {
            sy -= ((sy - box_rc.top + dh - 1) / dh) * dh;
        }

        int ex = rx ? (int)box_rc.right : (sx + 1), ey = ry ? (int)box_rc.bottom : (sy + 1);

        RECT vis = m_lh->cur_clip();
        if (rx && sx < vis.left - dw) {
            sx += ((vis.left - sx) / dw) * dw;
        }

        if (ry && sy < vis.top - dh) {
            sy += ((vis.top - sy) / dh) * dh;
        }

        if (rx && ex > vis.right) {
            ex = vis.right;
        }

        if (ry && ey > vis.bottom) {
            ey = vis.bottom;
        }

        for (int y = sy; y < ey; y += dh) {
            for (int x = sx; x < ex; x += dw) {
                m_lh->dib_blit_image(im, x, y, dw, dh, box_rc);
            }
        }
    }

    static float round_rect_coverage(float px, float py, const RECT &rc,
                                     const litehtml::border_radiuses &br)
    {
        float l = (float)rc.left, t = (float)rc.top, r = (float)rc.right, b = (float)rc.bottom;

        float w = r - l, h = b - t;
        if (w <= 0.0f || h <= 0.0f) {
            return 0.0f;
        }

        float rx = 0.0f, ry = 0.0f, cx = 0.0f, cy = 0.0f;

        if (px < l + br.top_left_x && py < t + br.top_left_y) {
            rx = (std::min)(br.top_left_x, w * 0.5f);
            ry = (std::min)(br.top_left_y, h * 0.5f);
            cx = l + rx;
            cy = t + ry;
        } else if (px > r - br.top_right_x && py < t + br.top_right_y) {
            rx = (std::min)(br.top_right_x, w * 0.5f);
            ry = (std::min)(br.top_right_y, h * 0.5f);
            cx = r - rx;
            cy = t + ry;
        } else if (px < l + br.bottom_left_x && py > b - br.bottom_left_y) {
            rx = (std::min)(br.bottom_left_x, w * 0.5f);
            ry = (std::min)(br.bottom_left_y, h * 0.5f);
            cx = l + rx;
            cy = b - ry;
        } else if (px > r - br.bottom_right_x && py > b - br.bottom_right_y) {
            rx = (std::min)(br.bottom_right_x, w * 0.5f);
            ry = (std::min)(br.bottom_right_y, h * 0.5f);
            cx = r - rx;
            cy = b - ry;
        } else {
            return 1.0f;
        }

        if (rx <= 0.5f || ry <= 0.5f) {
            return 1.0f;
        }

        float nx = (px - cx) / rx, ny = (py - cy) / ry;
        float d = std::sqrt(nx * nx + ny * ny);

        float edge = 1.0f / (std::max)(rx, ry);
        if (d <= 1.0f - edge) {
            return 1.0f;
        }

        if (d >= 1.0f + edge) {
            return 0.0f;
        }

        return (1.0f + edge - d) / (2.0f * edge);
    }

    static bool has_border_radius(const litehtml::border_radiuses &br)
    {
        return br.top_left_x > 0 || br.top_left_y > 0 || br.top_right_x > 0 || br.top_right_y > 0 ||
               br.bottom_left_x > 0 || br.bottom_left_y > 0 || br.bottom_right_x > 0 ||
               br.bottom_right_y > 0;
    }

    void draw_linear_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                              const litehtml::background_layer::linear_gradient &grad) override
    {
        if (!hdc || !m_lh->bb_px || grad.color_points.empty()) {
            return;
        }

        RECT box_rc = layer_box_rc(layer), clp;
        if (!rect_intersect(box_rc, m_lh->cur_clip(), clp)) {
            return;
        }

        if (clp.left < 0) {
            clp.left = 0;
        }

        if (clp.top < 0) {
            clp.top = 0;
        }

        if (clp.right > m_lh->bb_w) {
            clp.right = m_lh->bb_w;
        }

        if (clp.bottom > m_lh->bb_h) {
            clp.bottom = m_lh->bb_h;
        }

        if (clp.left >= clp.right || clp.top >= clp.bottom) {
            return;
        }

        float dx = grad.end.x - grad.start.x, dy = grad.end.y - grad.start.y;

        float len2 = dx * dx + dy * dy;
        if (len2 < 1e-6f) {
            return;
        }

        float inv_len2 = 1.0f / len2;
        bool use_rad = !layer.is_root && has_border_radius(layer.border_radius);

        for (int y = clp.top; y < clp.bottom; y++) {
            unsigned int *row = m_lh->bb_px + (size_t)y * (size_t)m_lh->bb_w;
            float fy = (float)y + 0.5f;
            float py = fy - grad.start.y;
            for (int x = clp.left; x < clp.right; x++) {
                float fx = (float)x + 0.5f;

                float cov =
                    use_rad ? round_rect_coverage(fx, fy, box_rc, layer.border_radius) : 1.0f;
                if (cov <= 0.0f) {
                    continue;
                }

                float px = fx - grad.start.x;
                float t = (px * dx + py * dy) * inv_len2;
                unsigned char r, g, b, a;
                sample_gradient_stops(grad.color_points, t, r, g, b, a);

                unsigned int ea =
                    (cov >= 0.999f) ? (unsigned int)a : (unsigned int)std::lround((float)a * cov);
                if (ea >= 255u) {
                    row[x] = ((unsigned int)r << 16) | ((unsigned int)g << 8) | b;
                } else if (ea > 0u) {
                    unsigned int d = row[x], ia = 255u - ea;
                    unsigned int rr = (r * ea + ((d >> 16) & 0xFFu) * ia + 127u) / 255u;
                    unsigned int gg = (g * ea + ((d >> 8) & 0xFFu) * ia + 127u) / 255u;
                    unsigned int bb = (b * ea + (d & 0xFFu) * ia + 127u) / 255u;
                    row[x] = (rr << 16) | (gg << 8) | bb;
                }
            }
        }
    }

    void draw_radial_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                              const litehtml::background_layer::radial_gradient &grad) override
    {
        if (!hdc || !m_lh->bb_px || grad.color_points.empty()) {
            return;
        }

        RECT box_rc = layer_box_rc(layer), clp;
        if (!rect_intersect(box_rc, m_lh->cur_clip(), clp)) {
            return;
        }

        if (clp.left < 0) {
            clp.left = 0;
        }

        if (clp.top < 0) {
            clp.top = 0;
        }

        if (clp.right > m_lh->bb_w) {
            clp.right = m_lh->bb_w;
        }

        if (clp.bottom > m_lh->bb_h) {
            clp.bottom = m_lh->bb_h;
        }

        if (clp.left >= clp.right || clp.top >= clp.bottom) {
            return;
        }

        float rx = grad.radius.x > 1e-4f ? grad.radius.x : 1.0f;
        float ry = grad.radius.y > 1e-4f ? grad.radius.y : 1.0f;
        bool use_rad = !layer.is_root && has_border_radius(layer.border_radius);
        for (int y = clp.top; y < clp.bottom; y++) {
            unsigned int *row = m_lh->bb_px + (size_t)y * (size_t)m_lh->bb_w;
            float fy = (float)y + 0.5f;
            float ny = (fy - grad.position.y) / ry;
            for (int x = clp.left; x < clp.right; x++) {
                float fx = (float)x + 0.5f;

                float cov =
                    use_rad ? round_rect_coverage(fx, fy, box_rc, layer.border_radius) : 1.0f;
                if (cov <= 0.0f) {
                    continue;
                }

                float nx = (fx - grad.position.x) / rx;
                float t = std::sqrt(nx * nx + ny * ny);
                unsigned char r, g, b, a;
                sample_gradient_stops(grad.color_points, t, r, g, b, a);

                unsigned int ea =
                    (cov >= 0.999f) ? (unsigned int)a : (unsigned int)std::lround((float)a * cov);
                if (ea >= 255u) {
                    row[x] = ((unsigned int)r << 16) | ((unsigned int)g << 8) | b;
                } else if (ea > 0u) {
                    unsigned int d = row[x], ia = 255u - ea;
                    unsigned int rr = (r * ea + ((d >> 16) & 0xFFu) * ia + 127u) / 255u;
                    unsigned int gg = (g * ea + ((d >> 8) & 0xFFu) * ia + 127u) / 255u;
                    unsigned int bb = (b * ea + (d & 0xFFu) * ia + 127u) / 255u;
                    row[x] = (rr << 16) | (gg << 8) | bb;
                }
            }
        }
    }

    void draw_conic_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer &layer,
                             const litehtml::background_layer::conic_gradient &grad) override
    {
        if (!hdc || !m_lh->bb_px || grad.color_points.empty()) {
            return;
        }

        RECT box_rc = layer_box_rc(layer), clp;
        if (!rect_intersect(box_rc, m_lh->cur_clip(), clp)) {
            return;
        }

        if (clp.left < 0) {
            clp.left = 0;
        }

        if (clp.top < 0) {
            clp.top = 0;
        }

        if (clp.right > m_lh->bb_w) {
            clp.right = m_lh->bb_w;
        }

        if (clp.bottom > m_lh->bb_h) {
            clp.bottom = m_lh->bb_h;
        }

        if (clp.left >= clp.right || clp.top >= clp.bottom) {
            return;
        }

        const float inv_2pi = 1.0f / 6.28318530718f;
        const float start_rad = grad.angle * (3.14159265359f / 180.0f);
        bool use_rad = !layer.is_root && has_border_radius(layer.border_radius);
        for (int y = clp.top; y < clp.bottom; y++) {
            unsigned int *row = m_lh->bb_px + (size_t)y * (size_t)m_lh->bb_w;
            float fy = (float)y + 0.5f;
            float dy = fy - grad.position.y;
            for (int x = clp.left; x < clp.right; x++) {
                float fx = (float)x + 0.5f;

                float cov =
                    use_rad ? round_rect_coverage(fx, fy, box_rc, layer.border_radius) : 1.0f;
                if (cov <= 0.0f) {
                    continue;
                }

                float dx = fx - grad.position.x;
                float ang = std::atan2(dx, -dy) - start_rad;

                float t = std::fmod(ang * inv_2pi, 1.0f);
                if (t < 0.0f) {
                    t += 1.0f;
                }

                unsigned char r, g, b, a;
                sample_gradient_stops(grad.color_points, t, r, g, b, a);

                unsigned int ea =
                    (cov >= 0.999f) ? (unsigned int)a : (unsigned int)std::lround((float)a * cov);
                if (ea >= 255u) {
                    row[x] = ((unsigned int)r << 16) | ((unsigned int)g << 8) | b;
                } else if (ea > 0u) {
                    unsigned int d = row[x], ia = 255u - ea;
                    unsigned int rr = (r * ea + ((d >> 16) & 0xFFu) * ia + 127u) / 255u;
                    unsigned int gg = (g * ea + ((d >> 8) & 0xFFu) * ia + 127u) / 255u;
                    unsigned int bb = (b * ea + (d & 0xFFu) * ia + 127u) / 255u;
                    row[x] = (rr << 16) | (gg << 8) | bb;
                }
            }
        }
    }

    void draw_borders(litehtml::uint_ptr hdc, const litehtml::borders &borders,
                      const litehtml::position &draw_pos, bool) override
    {
        if (!hdc || draw_pos.width <= 0 || draw_pos.height <= 0) {
            return;
        }

        if (!rect_visible(draw_pos.left(), draw_pos.top(), draw_pos.right(), draw_pos.bottom())) {
            return;
        }

        HDC dc = (HDC)hdc;

        auto side_vis = [](const litehtml::border &bd) {
            return bd.width > 0 && bd.style != litehtml::border_style_none &&
                   bd.style != litehtml::border_style_hidden && bd.color.alpha > 0;
        };
        bool vt = side_vis(borders.top), vr = side_vis(borders.right);

        bool vb = side_vis(borders.bottom), vl = side_vis(borders.left);
        if (!vt && !vr && !vb && !vl) {
            return;
        }

        int rx =
            (std::max)((std::max)(borders.radius.top_left_x, borders.radius.top_right_x),
                       (std::max)(borders.radius.bottom_left_x, borders.radius.bottom_right_x));
        int ry =
            (std::max)((std::max)(borders.radius.top_left_y, borders.radius.top_right_y),
                       (std::max)(borders.radius.bottom_left_y, borders.radius.bottom_right_y));
        bool uniform =
            vt && vr && vb && vl && borders.top.width == borders.right.width &&
            borders.top.width == borders.bottom.width && borders.top.width == borders.left.width &&
            borders.top.color == borders.right.color && borders.top.color == borders.bottom.color &&
            borders.top.color == borders.left.color && borders.top.color.alpha == 255 &&
            borders.top.style != litehtml::border_style_dotted &&
            borders.top.style != litehtml::border_style_dashed;
        bool safe_rr = (draw_pos.left() > -4096 && draw_pos.top() > -4096 &&
                        draw_pos.right() < 16384 && draw_pos.bottom() < 16384);

        if ((rx > 0 || ry > 0) && uniform && safe_rr) {
            int bw = borders.top.width, ins = bw / 2;

            HPEN pn = m_lh->gdi.get_pen(
                RGB(borders.top.color.red, borders.top.color.green, borders.top.color.blue), bw);
            if (pn) {
                HGDIOBJ op = SelectObject(dc, pn);
                HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
                RoundRect(dc, draw_pos.left() + ins, draw_pos.top() + ins, draw_pos.right() - ins,
                          draw_pos.bottom() - ins, rx * 2, ry * 2);
                SelectObject(dc, ob);
                SelectObject(dc, op);
            }

            return;
        }

        int x0 = draw_pos.left(), y0 = draw_pos.top(), x1 = draw_pos.right(),
            y1 = draw_pos.bottom();

        if (vt) {
            draw_border_side(dc, x0, y0, x1, y0 + borders.top.width, borders.top, true);
        }

        if (vb) {
            draw_border_side(dc, x0, y1 - borders.bottom.width, x1, y1, borders.bottom, true);
        }

        if (vl) {
            draw_border_side(dc, x0, y0, x0 + borders.left.width, y1, borders.left, false);
        }

        if (vr) {
            draw_border_side(dc, x1 - borders.right.width, y0, x1, y1, borders.right, false);
        }
    }

    void set_caption(const char *caption) override { m_lh->title = trim_ws(caption); }
    void set_base_url(const char *u) override
    {
        if (u && u[0]) {
            m_lh->base_url = m_lh->resolve_url(u, nullptr);
        }
    }
    void link(const std::shared_ptr<litehtml::document> &, const litehtml::element::ptr &) override
    {
    }
    void on_anchor_click(const char *, const litehtml::element::ptr &) override {}
    void on_mouse_event(const litehtml::element::ptr &, litehtml::mouse_event) override {}
    void set_cursor(const char *c) override { m_lh->cursor = c ? c : ""; }
    void get_language(litehtml::string &lang, litehtml::string &cult) const override
    {
        lang = "en";
        cult.clear();
    }

    void transform_text(litehtml::string &text, litehtml::text_transform tt) override
    {
        if (tt == litehtml::text_transform_uppercase) {
            for (size_t i = 0; i < text.size(); i++) {
                text[i] = ascii_up(text[i]);
            }
        } else if (tt == litehtml::text_transform_lowercase) {
            for (size_t i = 0; i < text.size(); i++) {
                text[i] = ascii_lo(text[i]);
            }
        } else if (tt == litehtml::text_transform_capitalize) {
            bool ws = true;
            for (size_t i = 0; i < text.size(); i++) {
                if ((unsigned char)text[i] <= ' ') {
                    ws = true;
                } else if (ws) {
                    text[i] = ascii_up(text[i]);
                    ws = false;
                }
            }
        }
    }

    void import_css(litehtml::string &text, const litehtml::string &url,
                    litehtml::string &baseurl) override
    {
        if (url.empty()) {
            return;
        }

        /* litehtml passes the quotes of @import "file.css" on. */
        std::string bare = url;

        if (bare.size() >= 2 && (bare[0] == '"' || bare[0] == '\'') && bare.back() == bare[0]) {
            bare = bare.substr(1, bare.size() - 2);
        }

        std::string resolved =
            m_lh->resolve_url(bare.c_str(), baseurl.empty() ? nullptr : baseurl.c_str());

        if (resolved.empty() || css_url_is_inactive_theme(resolved, m_lh->light_theme)) {
            return;
        }

        std::string css, css_base;

        if (bnet_str_iprefix(resolved.c_str(), "data:")) {
            FetchOpts fo;
            std::memset(&fo, 0, sizeof fo);
            fo.max_body = kCssMaxBytes;

            FetchResult *r = bnet_fetch(resolved.c_str(), &fo);
            if (r && r->ok && r->body) {
                css.assign(r->body, r->body_len);
            }

            bnet_free_result(r);
            css_base = baseurl;
        } else if (!css_cache_get(resolved, m_lh->insecure_origin, css, css_base)) {
            return; /* not loaded by blh_css_begin() .. blh_css_finish() */
        }

        text = preprocess_css(css, m_lh->css_vars, m_lh->css_root_vars, m_lh->light_theme);
        baseurl = css_base;
    }

    void set_clip(const litehtml::position &pos, const litehtml::border_radiuses &) override
    {
        ClipEntry ce;
        ce.saved_dc = 0;
        RECT req = {(LONG)std::floor(pos.left()), (LONG)std::floor(pos.top()),
                    (LONG)std::ceil(pos.right()), (LONG)std::ceil(pos.bottom())};

        RECT cur = m_lh->cur_clip();
        if (!rect_intersect(cur, req, ce.rc)) {
            ce.rc.left = ce.rc.right = cur.left;
            ce.rc.top = ce.rc.bottom = cur.top;
        }

        /* Stay safely under PetraOS MAX_DC_SAVE=8 (base_save uses 1). */
        if (m_lh->paint_dc && m_lh->gdi_save_depth < 5) {
            int sv = SaveDC(m_lh->paint_dc);
            if (sv != 0) {
                ce.saved_dc = sv;
                m_lh->gdi_save_depth++;
                IntersectClipRect(m_lh->paint_dc, ce.rc.left, ce.rc.top, ce.rc.right, ce.rc.bottom);
            }
        }

        m_lh->clip_stack.push_back(ce);
    }

    void del_clip() override
    {
        if (m_lh->clip_stack.size() <= 1) {
            return;
        }

        ClipEntry ce = m_lh->clip_stack.back();
        m_lh->clip_stack.pop_back();

        if (m_lh->paint_dc && ce.saved_dc) {
            RestoreDC(m_lh->paint_dc, ce.saved_dc);

            if (m_lh->gdi_save_depth > 0) {
                m_lh->gdi_save_depth--;
            }
        }
    }

    void get_viewport(litehtml::position &client) const override
    {
        client.x = 0;
        client.y = (litehtml::pixel_t)(m_lh->in_paint ? m_lh->paint_top_y : 0);
        client.width = (litehtml::pixel_t)(m_lh->viewport_w > 0 ? m_lh->viewport_w : 800);
        client.height = (litehtml::pixel_t)(
            m_lh->in_paint ? (m_lh->paint_view_h > 0 ? m_lh->paint_view_h : m_lh->viewport_h)
                           : (m_lh->viewport_h > 0 ? m_lh->viewport_h : 600));
    }

    litehtml::element::ptr create_element(const char *tag_name,
                                          const litehtml::string_map &attributes,
                                          const std::shared_ptr<litehtml::document> &doc) override
    {
        if (!tag_name) {
            return nullptr;
        }

        if (bnet_str_ieq(tag_name, "input")) {
            auto it_type = attributes.find("type");
            std::string tp = (it_type != attributes.end()) ? it_type->second : "text";

            if (bnet_str_ieq(tp.c_str(), "hidden")) {
                return std::make_shared<PetraCtrlElement>(doc, 0, 0);
            }

            if (bnet_str_ieq(tp.c_str(), "checkbox") || bnet_str_ieq(tp.c_str(), "radio")) {
                return std::make_shared<PetraCtrlElement>(doc, 16, 16);
            }

            if (bnet_str_ieq(tp.c_str(), "submit") || bnet_str_ieq(tp.c_str(), "button") ||
                bnet_str_ieq(tp.c_str(), "reset")) {
                auto it_v = attributes.find("value");
                std::string lbl = (it_v != attributes.end() && !it_v->second.empty())
                                      ? it_v->second
                                      : (bnet_str_ieq(tp.c_str(), "reset") ? "Reset" : "Submit");
                int bw = (std::min)(280, (std::max)(72, (int)lbl.size() * 8 + 22));
                return std::make_shared<PetraCtrlElement>(doc, bw, 26);
            }

            int w = 200;

            auto it_sz = attributes.find("size");
            if (it_sz != attributes.end()) {
                int cols = std::atoi(it_sz->second.c_str());
                if (cols > 0) {
                    w = (std::min)(480, (std::max)(48, cols * 8 + 14));
                }
            }

            return std::make_shared<PetraCtrlElement>(doc, w, 26);
        }

        if (bnet_str_ieq(tag_name, "textarea")) {
            int cols = 32, rows = 3;

            auto ic = attributes.find("cols"), ir = attributes.find("rows");
            if (ic != attributes.end()) {
                int v = std::atoi(ic->second.c_str());
                if (v > 0) {
                    cols = (std::min)(v, 80);
                }
            }

            if (ir != attributes.end()) {
                int v = std::atoi(ir->second.c_str());
                if (v > 0) {
                    rows = (std::min)(v, 12);
                }
            }

            return std::make_shared<PetraCtrlElement>(doc, cols * 8 + 12, rows * 18 + 10);
        }

        if (bnet_str_ieq(tag_name, "select")) {
            return std::make_shared<PetraCtrlElement>(doc, 140, 26);
        }

        return nullptr;
    }

    void get_media_features(litehtml::media_features &media) const override
    {
        media.type = litehtml::media_type_screen;
        media.width = m_lh->viewport_w > 0 ? m_lh->viewport_w : 800;
        media.height = m_lh->viewport_h > 0 ? m_lh->viewport_h : 600;
        media.device_width = media.width;
        media.device_height = media.height;
        media.color = 8;
        media.color_index = 0;
        media.monochrome = 0;
        media.resolution = 96;
    }
};
