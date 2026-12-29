// [linux-port] GDI+ implementation over port_gdi rasterizer: real
// bitmaps/paths/fonts with CPU fills, strokes, gradients, texture
// brushes and TTF text. Unsupported operations (image codecs,
// metafiles) return Ok with no effect. See gdi_raster.h for scope.
#include <windows.h>
#include <gdiplus.h>

#include "gdi_raster.h"
#include <cairo.h> // [linux-port] Cairo is the GDI+ raster backend
#include <mutex>
#include <unordered_map>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {
using namespace Gdiplus;
using openusm::port_gdi::BrushEval;
using openusm::port_gdi::FamilyData;
using openusm::port_gdi::FontObjData;
using PortPathData = openusm::port_gdi::PathData;
using openusm::port_gdi::Seg;

struct Mat6 { float m11=1,m12=0,m21=0,m22=1,m31=0,m32=0; };
Mat6 from_gdi(const Matrix& m) { REAL e[6]; m.GetElements(e); return {e[0],e[1],e[2],e[3],e[4],e[5]}; }
Matrix to_gdi(const Mat6& m) { return Matrix(m.m11,m.m12,m.m21,m.m22,m.m31,m.m32); }
Mat6 mul6(const Mat6& a, const Mat6& b) {
    Mat6 r;
    r.m11 = a.m11 * b.m11 + a.m12 * b.m21;
    r.m12 = a.m11 * b.m12 + a.m12 * b.m22;
    r.m21 = a.m21 * b.m11 + a.m22 * b.m21;
    r.m22 = a.m21 * b.m12 + a.m22 * b.m22;
    r.m31 = a.m31 * b.m11 + a.m32 * b.m21 + b.m31;
    r.m32 = a.m31 * b.m12 + a.m32 * b.m22 + b.m32;
    return r;
}
PointF xform_point(const Mat6& m, const PointF& p) {
    return {p.X * m.m11 + p.Y * m.m21 + m.m31, p.X * m.m12 + p.Y * m.m22 + m.m32};
}
void invert_matrix6(const Mat6& m, float& det_out, Mat6& inv) {
    const float det = m.m11 * m.m22 - m.m12 * m.m21;
    det_out = det;
    if (std::fabs(det) < 1e-12f) { inv = Mat6{}; return; }
    inv.m11 = m.m22 / det; inv.m12 = -m.m12 / det;
    inv.m21 = -m.m21 / det; inv.m22 = m.m11 / det;
    inv.m31 = -(m.m31 * inv.m11 + m.m32 * inv.m21);
    inv.m32 = -(m.m31 * inv.m12 + m.m32 * inv.m22);
}
Mat6 mat6_of_gdi(GDIPCONST GpMatrix* m);      // defined after GObj (uses its storage)
void set_gdi_matrix_from_mat6(GpMatrix* out, const Mat6& m);

struct GObj {
    enum class Kind { Bitmap, Graphics, Path, Pen, Brush, Font, Family, StringFormat, Matrix, Region, ImageAttrs, FontCollection };
    Kind kind = Kind::Bitmap;
    GObj(Kind k) : kind(k) {}
    ~GObj() {
        if (cr) cairo_destroy(cr);
        if (surface) cairo_surface_destroy(surface);
    }
    GObj(const GObj&) = delete;
    GObj& operator=(const GObj&) = delete;
    // Bitmap
    int bw = 0, bh = 0, bstride = 0;
    unsigned bformat = 0;
    std::vector<std::uint8_t> pixels;
    std::uint8_t* external = nullptr;
    // Cairo backing (image surface for Bitmap, context for Graphics)
    cairo_surface_t* surface = nullptr;
    cairo_t* cr = nullptr;
    // Graphics
    GpBitmap* target = nullptr;
    float dpi_x = 96.f, dpi_y = 96.f;
    Mat6 transform{};
    int smoothing = 0, interp = 0, pixel_offset = 0, comp = 0, text_hint = 0;
    RectF clip{0, 0, 1e9f, 1e9f};
    bool has_clip = false;
    bool has_clip_path = false;
    PortPathData clip_path{};
    // Path
    PortPathData path;
    // Pen
    float pen_width = 1.f;
    std::uint32_t pen_color = 0xFF000000;
    int pen_join = 0, pen_cap_start = 0, pen_cap_end = 0, pen_dash_style = 1;
    // Brush
    int brush_kind = 0;  // 0 solid, 1 linear-grad, 2 path-grad, 3 texture, 4 hatch
    std::uint32_t solid = 0xFFFFFFFF;
    std::vector<std::uint32_t> grad_colors;
    std::vector<float> grad_positions;
    PointF grad_p1{}, grad_p2{};
    int grad_wrap = 0;
    GpBitmap* texture_image = nullptr;
    int texture_wrap = 0;
    Mat6 texture_matrix{};
    // Font / family
    std::shared_ptr<FamilyData> family;
    int font_style = 0;
    float font_size = 12.f;
    // StringFormat (flags only; layout behaviour approximated in rasterizer)
    int format_flags = 0;
    // Matrix
    Mat6 mat{};
    // Region
    RectF region_rect{};
    // ImageAttributes
    float color_matrix[25] = {1,0,0,0,0, 0,1,0,0,0, 0,0,1,0,0, 0,0,0,1,0, 0,0,0,0,1};
    bool has_color_matrix = false;
    int wrap_mode = 0;
};

template <class T> GObj* as_obj(T* p) { return reinterpret_cast<GObj*>(p); }
template <class T> GObj* as_obj(const T* p) { return const_cast<GObj*>(reinterpret_cast<const GObj*>(p)); }

GObj* new_obj(GObj::Kind kind) { return new GObj(kind); }
Mat6 mat6_of_gdi(GDIPCONST GpMatrix* m) {
    // [linux-port] GpMatrix* IS our GObj storage; never reinterpret_cast it
    // to Gdiplus::Matrix& (GetElements would read nativeMatrix from offset 0,
    // i.e. our kind enum, and dereference a wild pointer - the bt-3 crash).
    GObj* o = as_obj(m);
    return o ? o->mat : Mat6{};
}
void set_gdi_matrix_from_mat6(GpMatrix* out, const Mat6& m) {
    GObj* o = as_obj(out); // [linux-port] same rule as mat6_of_gdi: GObj storage, not a wrapper object
    if (o) o->mat = m;
}
std::uint8_t* bitmap_pixels(GObj* b) { return b->external ? b->external : b->pixels.data(); }
int bitmap_stride(GObj* b) { return b->bstride ? b->bstride : b->bw * 4; }
std::uint32_t argb_of(const Color& c) {
    return (std::uint32_t(c.GetAlpha()) << 24) | (std::uint32_t(c.GetRed()) << 16) |
           (std::uint32_t(c.GetGreen()) << 8) | std::uint32_t(c.GetBlue());
}


struct SavedState {
    Mat6 transform{};
    RectF clip{0, 0, 1e9f, 1e9f};
    bool has_clip = false;
    bool has_clip_path = false;
    PortPathData clip_path{};
    int smoothing = 0, interp = 0, pixel_offset = 0, comp = 0, text_hint = 0;
};
std::mutex g_saved_mutex;
std::unordered_map<DWORD, SavedState> g_saved_states;
DWORD g_next_saved_state = 1;
DWORD alloc_saved_state(SavedState&& state) {
    std::lock_guard<std::mutex> lock(g_saved_mutex);
    DWORD id = g_next_saved_state++;
    if (id == 0) id = g_next_saved_state++;
    g_saved_states[id] = std::move(state);
    return id;
}
bool take_saved_state(DWORD id, SavedState& out) {
    std::lock_guard<std::mutex> lock(g_saved_mutex);
    auto it = g_saved_states.find(id);
    if (it == g_saved_states.end()) return false;
    out = std::move(it->second);
    g_saved_states.erase(it);
    return true;
}
bool ensure_bitmap_surface(GObj* b) {
    if (!b || b->surface) return b && b->surface;
    std::uint8_t* data = b->external ? b->external : b->pixels.data();
    if (!data) return false;
    b->surface = cairo_image_surface_create_for_data(data, CAIRO_FORMAT_ARGB32, int(b->bw), int(b->bh), int(bitmap_stride(b))); // [linux-port] cairo signature: (data, format, w, h, stride)
    if (!b->surface || cairo_surface_status(b->surface) != CAIRO_STATUS_SUCCESS) {
        if (b->surface) cairo_surface_destroy(b->surface);
        b->surface = nullptr;
        return false;
    }
    return true;
}
void flush_bitmap(GObj* b) { if (b && b->surface) cairo_surface_flush(b->surface); }
void mark_bitmap_dirty(GObj* b) { if (b && b->surface) cairo_surface_mark_dirty(b->surface); }
cairo_t* ensure_graphics_cr(GObj* g) {
    if (!g) return nullptr;
    GObj* target = g->target ? as_obj(g->target) : nullptr;
    if (!target || !ensure_bitmap_surface(target)) return nullptr;
    if (!g->cr) g->cr = cairo_create(target->surface);
    return (g->cr && cairo_status(g->cr) == CAIRO_STATUS_SUCCESS) ? g->cr : nullptr;
}
void sync_graphics_transform(GObj* g) {
    cairo_t* cr = ensure_graphics_cr(g);
    if (!cr) return;
    cairo_identity_matrix(cr);
    cairo_matrix_t m{g->transform.m11, g->transform.m12, g->transform.m21,
                     g->transform.m22, g->transform.m31, g->transform.m32};
    cairo_transform(cr, &m);
}
void apply_graphics_clip(GObj* g) {
    cairo_t* cr = ensure_graphics_cr(g);
    if (!cr) return;
    cairo_reset_clip(cr);
    if (g->has_clip_path) {
        extern void replay_cairo_path(cairo_t*, const PortPathData&);
        cairo_identity_matrix(cr); // [linux-port] clip_path already frozen in device space
        replay_cairo_path(cr, g->clip_path);
        cairo_clip(cr);
        sync_graphics_transform(g); // restore user transform for subsequent drawing (clip persists)
    } else if (g->has_clip) {
        sync_graphics_transform(g);
        cairo_rectangle(cr, g->clip.X, g->clip.Y, g->clip.Width, g->clip.Height);
        cairo_clip(cr);
    }
}
void replay_cairo_path(cairo_t* cr, const PortPathData& path) {
    cairo_new_path(cr);
    for (const auto& s : path.segs) {
        if (s.type == 0) cairo_move_to(cr, s.a.X, s.a.Y);
        else if (s.type == 1) cairo_line_to(cr, s.a.X, s.a.Y);
        else cairo_curve_to(cr, s.a.X, s.a.Y, s.b.X, s.b.Y, s.c.X, s.c.Y);
    }
}
void argb_to_rgba_doubles(std::uint32_t argb, double& r, double& g, double& b, double& a) {
    a = double((argb >> 24) & 0xFF) / 255.0;
    r = double((argb >> 16) & 0xFF) / 255.0;
    g = double((argb >> 8) & 0xFF) / 255.0;
    b = double(argb & 0xFF) / 255.0;
}
cairo_extend_t wrap_to_extend(int wrap) {
    switch (wrap) {
        case WrapModeTile: return CAIRO_EXTEND_REPEAT;
        case WrapModeTileFlipX: return CAIRO_EXTEND_REFLECT; // [linux-port] Cairo has no X-only reflect
        case WrapModeTileFlipY: return CAIRO_EXTEND_REFLECT; // [linux-port] Cairo has no Y-only reflect
        case WrapModeTileFlipXY: return CAIRO_EXTEND_REFLECT;
        case WrapModeClamp: return CAIRO_EXTEND_PAD;
        default: return CAIRO_EXTEND_NONE;
    }
}
cairo_pattern_t* make_brush_pattern(GObj* brush) {
    if (!brush) return cairo_pattern_create_rgba(1, 1, 1, 1);
    double r, g, b, a;
    switch (brush->brush_kind) {
        case 1: case 2: {
            if (brush->grad_colors.size() >= 2) {
                cairo_pattern_t* pat;
                if (brush->brush_kind == 2 && brush->grad_p1.X == brush->grad_p2.X && brush->grad_p1.Y == brush->grad_p2.Y) {
                    argb_to_rgba_doubles(brush->grad_colors[0], r, g, b, a);
                    return cairo_pattern_create_rgba(r, g, b, a);
                }
                pat = cairo_pattern_create_linear(brush->grad_p1.X, brush->grad_p1.Y, brush->grad_p2.X, brush->grad_p2.Y);
                for (std::size_t i = 0; i < brush->grad_colors.size(); ++i) {
                    const float pos = i < brush->grad_positions.size() ? brush->grad_positions[i]
                        : float(i) / float(brush->grad_colors.size() - 1);
                    argb_to_rgba_doubles(brush->grad_colors[i], r, g, b, a);
                    cairo_pattern_add_color_stop_rgba(pat, std::clamp(pos, 0.f, 1.f), r, g, b, a);
                }
                cairo_pattern_set_extend(pat, wrap_to_extend(brush->grad_wrap));
                return pat;
            }
            [[fallthrough]];
        }
        case 3: {
            GObj* img = brush->texture_image ? as_obj(brush->texture_image) : nullptr;
            if (img && ensure_bitmap_surface(img)) {
                flush_bitmap(img);
                cairo_pattern_t* pat = cairo_pattern_create_for_surface(img->surface);
                cairo_pattern_set_extend(pat, wrap_to_extend(brush->texture_wrap));
                cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
                cairo_matrix_t m{brush->texture_matrix.m11, brush->texture_matrix.m12, brush->texture_matrix.m21,
                                 brush->texture_matrix.m22, brush->texture_matrix.m31, brush->texture_matrix.m32};
                cairo_pattern_set_matrix(pat, &m);
                return pat;
            }
            [[fallthrough]];
        }
        default: {
            argb_to_rgba_doubles(brush->solid, r, g, b, a);
            return cairo_pattern_create_rgba(r, g, b, a);
        }
    }
}
std::string utf8_from_wide(const wchar_t* text, int length) {
    std::string out;
    if (!text) return out;
    if (length < 0) length = int(std::wcslen(text));
    for (int i = 0; i < length; ++i) {
        std::uint32_t cp = static_cast<std::uint32_t>(text[i]);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < length) {
            const std::uint32_t lo = static_cast<std::uint32_t>(text[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); ++i; }
        }
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
        else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 63)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
    }
    return out;
}
void set_cairo_font(cairo_t* cr, const FontObjData& font) {
    const std::string family = font.family && !font.family->name.empty() ? font.family->name : std::string{"sans"};
    const cairo_font_slant_t slant = (font.style & FontStyleItalic) ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL;
    const cairo_font_weight_t weight = (font.style & FontStyleBold) ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL;
    cairo_select_font_face(cr, family.c_str(), slant, weight);
    cairo_set_font_size(cr, font.size > 0 ? font.size : 12.0);
}
float cairo_font_ascent(cairo_t* cr) {
    cairo_font_extents_t ext{};
    cairo_font_extents(cr, &ext);
    return float(ext.ascent);
}
GpStatus fill_with_brush_cairo(GObj* gobj, GpBrush* brush, const PortPathData& path, bool winding) {
    cairo_t* cr = ensure_graphics_cr(gobj);
    if (!cr) return GenericError;
    sync_graphics_transform(gobj);
    replay_cairo_path(cr, path);
    cairo_set_fill_rule(cr, winding ? CAIRO_FILL_RULE_WINDING : CAIRO_FILL_RULE_EVEN_ODD);
    cairo_pattern_t* pat = make_brush_pattern(as_obj(const_cast<GpBrush*>(brush)));
    if (!pat) return GenericError;
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);
    return Ok;
}
GpStatus stroke_with_pen_cairo(GObj* gobj, GObj* pen, const PortPathData& path) {
    cairo_t* cr = ensure_graphics_cr(gobj);
    if (!cr || !pen) return GenericError;
    sync_graphics_transform(gobj);
    replay_cairo_path(cr, path);
    cairo_set_line_width(cr, pen->pen_width > 0 ? pen->pen_width : 1.0);
    cairo_set_line_join(cr, pen->pen_join == LineJoinRound ? CAIRO_LINE_JOIN_ROUND
                             : pen->pen_join == LineJoinBevel ? CAIRO_LINE_JOIN_BEVEL
                                                              : CAIRO_LINE_JOIN_MITER);
    cairo_set_line_cap(cr, pen->pen_cap_end == LineCapRound ? CAIRO_LINE_CAP_ROUND
                               : pen->pen_cap_end == LineCapSquare ? CAIRO_LINE_CAP_SQUARE
                                                                   : CAIRO_LINE_CAP_BUTT);
    double r, g, b, a;
    argb_to_rgba_doubles(pen->pen_color, r, g, b, a);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_stroke(cr);
    return Ok;
}
FontObjData font_data_of(GObj* fo) {
    FontObjData d;
    d.family = fo ? fo->family : nullptr;
    d.style = fo ? fo->font_style : 0;
    d.size = fo ? fo->font_size : 12.f;
    return d;
}
std::uint32_t unpack_premul(std::uint32_t premul) { return premul; }
std::string narrow_stub(const wchar_t* text) {
    std::string out;
    if (!text) return out;
    for (const wchar_t* p = text; *p; ++p) {
        const std::uint32_t cp = static_cast<std::uint32_t>(*p);
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 63)); }
        else { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
    }
    return out;
}
}  // namespace

namespace openusm::port_gdi {
BrushEval sample_brush(Gdiplus::GpBrush* brush, float x, float y) {
    BrushEval ev;
    GObj* b = as_obj(brush);
    if (!b) return ev;
    const auto premul = [](unsigned a, unsigned r, unsigned g, unsigned bl) -> std::uint32_t {
        return (std::min(a, 255u) << 24) | (std::min(r, 255u) << 16) |
               (std::min(g, 255u) << 8) | std::min(bl, 255u);
    };
    const auto premul_from_argb = [&](std::uint32_t argb) {
        const unsigned a = (argb >> 24) & 0xFF;
        return premul(a, ((argb >> 16) & 0xFF) * a / 255, ((argb >> 8) & 0xFF) * a / 255, (argb & 0xFF) * a / 255);
    };
    switch (b->brush_kind) {
        case 1: {  // linear gradient
            const float dx = b->grad_p2.X - b->grad_p1.X, dy = b->grad_p2.Y - b->grad_p1.Y;
            const float len2 = dx * dx + dy * dy;
            float t = len2 > 0 ? ((x - b->grad_p1.X) * dx + (y - b->grad_p1.Y) * dy) / len2 : 0.f;
            if (b->grad_wrap == WrapModeTileFlipXY) {
                t = std::fmod(t, 2.f);
                if (t < 0) t += 2.f;
                if (t > 1.f) t = 2.f - t;
            } else t = std::clamp(t, 0.f, 1.f);
            if (b->grad_colors.size() < 2) { ev.premul_argb = premul_from_argb(b->grad_colors.empty() ? 0xFFFFFFFFu : b->grad_colors[0]); return ev; }
            std::size_t hi = 1;
            while (hi + 1 < b->grad_positions.size() && b->grad_positions[hi] < t) ++hi;
            const float p0 = b->grad_positions[hi - 1], p1 = b->grad_positions[hi];
            const float f = p1 > p0 ? (t - p0) / (p1 - p0) : 0.f;
            const std::uint32_t c0 = b->grad_colors[hi - 1], c1 = b->grad_colors[hi];
            const auto chan = [&](unsigned s0, unsigned s1) { return unsigned(std::lround(s0 + (int(s1) - int(s0)) * f)); };
            ev.premul_argb = premul_from_argb(
                (chan((c0 >> 24) & 0xFF, (c1 >> 24) & 0xFF) << 24) |
                (chan((c0 >> 16) & 0xFF, (c1 >> 16) & 0xFF) << 16) |
                (chan((c0 >> 8) & 0xFF, (c1 >> 8) & 0xFF) << 8) |
                chan(c0 & 0xFF, c1 & 0xFF));
            return ev;
        }
        case 3: {  // texture brush
            GObj* img = as_obj(b->texture_image);
            if (!img || !img->bw || !img->bh) return ev;
            float det = 0;
            Mat6 inv;
            invert_matrix6(b->texture_matrix, det, inv);
            const PointF uv = xform_point(inv, {x, y});
            int ix = int(std::floor(uv.X)), iy = int(std::floor(uv.Y));
            if (b->texture_wrap == WrapModeTileFlipXY) {
                auto flip = [](int v, int n) {
                    int period = 2 * n;
                    int m = ((v % period) + period) % period;
                    return m < n ? m : period - 1 - m;
                };
                ix = flip(ix, img->bw);
                iy = flip(iy, img->bh);
            } else if (b->texture_wrap == WrapModeClamp) {
                ix = std::clamp(ix, 0, img->bw - 1);
                iy = std::clamp(iy, 0, img->bh - 1);
            } else {
                ix = ((ix % img->bw) + img->bw) % img->bw;
                iy = ((iy % img->bh) + img->bh) % img->bh;
            }
            const std::uint8_t* px = bitmap_pixels(img) + std::size_t(iy) * std::size_t(bitmap_stride(img)) + std::size_t(ix) * 4;
            std::uint32_t v = 0;
            std::memcpy(&v, px, 4);
            // Stored bytes are B,G,R,A premultiplied; as a little-endian
            // uint32 that is exactly 0xAARRGGBB, the premultiplied ARGB value.
            ev.premul_argb = v;
            return ev;
        }
        default:
            ev.premul_argb = premul_from_argb(b->solid);
            return ev;
    }
}
}  // namespace openusm::port_gdi

extern "C" {

// ---------- lifecycle ----------
GpStatus GdiplusStartup(ULONG_PTR* token, GDIPCONST GdiplusStartupInput*, GdiplusStartupOutput*) {
    if (token) *token = 1;
    return Ok;
}
VOID GdiplusShutdown(ULONG_PTR) {}
void* GdipAlloc(size_t n) { return std::malloc(n ? n : 1); }
void GdipFree(void* p) { std::free(p); }

// ---------- bitmap ----------
GpStatus GdipCreateBitmapFromScan0(INT width, INT height, INT stride, PixelFormat format, BYTE* scan0, GpBitmap** bitmap) {
    if (!bitmap || width <= 0 || height <= 0) return InvalidParameter;
    GObj* b = new_obj(GObj::Kind::Bitmap);
    b->bw = width; b->bh = height;
    b->bstride = stride ? stride : width * 4;
    b->bformat = unsigned(format);
    if (scan0) b->external = scan0;
    else b->pixels.assign(std::size_t(height) * std::size_t(b->bstride), 0);
    if (!ensure_bitmap_surface(b)) { delete b; return GenericError; }
    *bitmap = reinterpret_cast<GpBitmap*>(b);
    return Ok;
}
GpStatus GdipGetImageGraphicsContext(GpImage* image, GpGraphics** graphics) {
    if (!image || !graphics) return InvalidParameter;
    GObj* g = new_obj(GObj::Kind::Graphics);
    g->target = reinterpret_cast<GpBitmap*>(image);
    if (!ensure_graphics_cr(g)) { delete g; return GenericError; }
    *graphics = reinterpret_cast<GpGraphics*>(g);
    return Ok;
}
GpStatus GdipBitmapLockBits(GpBitmap* bitmap, GDIPCONST GpRect* rect, UINT flags, PixelFormat format, BitmapData* locked) {
    GObj* b = as_obj(bitmap);
    if (!b || !locked) return InvalidParameter;
    const int x = rect ? rect->X : 0, y = rect ? rect->Y : 0;
    const int w = rect ? rect->Width : b->bw, h = rect ? rect->Height : b->bh;
    locked->Width = UINT(w); locked->Height = UINT(h);
    locked->Stride = bitmap_stride(b);
    locked->PixelFormat = format;
    locked->Reserved = 0;
    flush_bitmap(b); // [linux-port] external writes must not race Cairo's cache
    locked->Scan0 = bitmap_pixels(b) + std::size_t(y) * std::size_t(locked->Stride) + std::size_t(x) * 4;
    (void)flags;
    return Ok;
}
GpStatus GdipBitmapUnlockBits(GpBitmap* bitmap, BitmapData*) { mark_bitmap_dirty(as_obj(bitmap)); return Ok; }
GpStatus GdipDisposeImage(GpImage* image) { delete as_obj(image); return Ok; }
GpStatus GdipGetImageWidth(GpImage* image, UINT* width) { GObj* b = as_obj(image); if (!b || !width) return InvalidParameter; *width = UINT(b->bw); return Ok; }
GpStatus GdipGetImageHeight(GpImage* image, UINT* height) { GObj* b = as_obj(image); if (!b || !height) return InvalidParameter; *height = UINT(b->bh); return Ok; }
GpStatus GdipGetImagePixelFormat(GpImage* image, PixelFormat* format) { GObj* b = as_obj(image); if (!b || !format) return InvalidParameter; *format = PixelFormat(b->bformat); return Ok; }
GpStatus GdipGetImageHorizontalResolution(GpImage*, REAL* res) { if (res) *res = 96.f; return Ok; }
GpStatus GdipGetImageVerticalResolution(GpImage*, REAL* res) { if (res) *res = 96.f; return Ok; }
GpStatus GdipCloneImage(GpImage* image, GpImage** clone) {
    GObj* src = as_obj(image);
    if (!src || !clone) return InvalidParameter;
    GObj* b = new_obj(GObj::Kind::Bitmap);
    b->bw = src->bw; b->bh = src->bh; b->bstride = bitmap_stride(src); b->bformat = src->bformat;
    flush_bitmap(src); // [linux-port] read stable bytes before copying
    b->pixels.assign(bitmap_pixels(src), bitmap_pixels(src) + std::size_t(src->bh) * std::size_t(bitmap_stride(src)));
    if (!ensure_bitmap_surface(b)) { delete b; return GenericError; }
    *clone = reinterpret_cast<GpImage*>(b);
    return Ok;
}
GpStatus GdipSetImageAttributesColorMatrix(GpImageAttributes* attrs, int, BOOL, GDIPCONST ColorMatrix* matrix) {
    GObj* a = as_obj(attrs);
    if (!a || !matrix) return InvalidParameter;
    // ColorMatrix is std::array<std::array<double,5>,5>-compatible layout
    const auto* f = reinterpret_cast<const float*>(matrix);
    for (int i = 0; i < 25; ++i) a->color_matrix[i] = f[i];
    a->has_color_matrix = true;
    return Ok;
}
GpStatus GdipSetImageAttributesWrapMode(GpImageAttributes* attrs, WrapMode mode) {
    GObj* a = as_obj(attrs);
    if (!a) return InvalidParameter;
    a->wrap_mode = int(mode);
    return Ok;
}

// ---------- graphics ----------
GpStatus GdipDeleteGraphics(GpGraphics* graphics) { delete as_obj(graphics); return Ok; }
GpStatus GdipGetDC(GpGraphics*, HDC* hdc) { if (hdc) *hdc = nullptr; return Ok; }
GpStatus GdipReleaseDC(GpGraphics*, HDC) { return Ok; }
GpStatus GdipSetPageUnit(GpGraphics*, Unit) { return Ok; }
GpStatus GdipGetPageUnit(GDIPCONST GpGraphics*, Unit* unit) { if (unit) *unit = UnitPixel; return Ok; }
GpStatus GdipSetPageScale(GpGraphics*, REAL) { return Ok; }
GpStatus GdipGetPageScale(GDIPCONST GpGraphics*, REAL* scale) { if (scale) *scale = 1.f; return Ok; }
GpStatus GdipSetSmoothingMode(GpGraphics* g, SmoothingMode mode) { GObj* o = as_obj(g); if (o) o->smoothing = int(mode); return Ok; }
GpStatus GdipGetSmoothingMode(GDIPCONST GpGraphics* g, SmoothingMode* mode) { if (mode) *mode = SmoothingMode(as_obj(g) ? as_obj(g)->smoothing : int(SmoothingModeNone)); return Ok; }
GpStatus GdipSetInterpolationMode(GpGraphics* g, InterpolationMode mode) { GObj* o = as_obj(g); if (o) o->interp = int(mode); return Ok; }
GpStatus GdipGetInterpolationMode(GDIPCONST GpGraphics* g, InterpolationMode* mode) { if (mode) *mode = InterpolationMode(as_obj(g)->interp); return Ok; }
GpStatus GdipSetPixelOffsetMode(GpGraphics* g, PixelOffsetMode mode) { GObj* o = as_obj(g); if (o) o->pixel_offset = int(mode); return Ok; }
GpStatus GdipGetPixelOffsetMode(GDIPCONST GpGraphics* g, PixelOffsetMode* mode) { if (mode) *mode = PixelOffsetMode(as_obj(g)->pixel_offset); return Ok; }
GpStatus GdipSetCompositingMode(GpGraphics* g, CompositingMode mode) { GObj* o = as_obj(g); if (o) o->comp = int(mode); return Ok; }
GpStatus GdipGetCompositingMode(GDIPCONST GpGraphics* g, CompositingMode* mode) { if (mode) *mode = CompositingMode(as_obj(g)->comp); return Ok; }
GpStatus GdipSetTextRenderingHint(GpGraphics* g, TextRenderingHint hint) { GObj* o = as_obj(g); if (o) o->text_hint = int(hint); return Ok; }
GpStatus GdipGetTextRenderingHint(GDIPCONST GpGraphics* g, TextRenderingHint* hint) { if (hint) *hint = TextRenderingHint(as_obj(g)->text_hint); return Ok; }
GpStatus GdipSetRenderingOrigin(GpGraphics*, int, int) { return Ok; }
GpStatus GdipGetRenderingOrigin(GDIPCONST GpGraphics*, int* x, int* y) { if (x) *x = 0; if (y) *y = 0; return Ok; }
GpStatus GdipSetTextContrast(GpGraphics*, UINT) { return Ok; }
GpStatus GdipGetTextContrast(GDIPCONST GpGraphics*, UINT* contrast) { if (contrast) *contrast = 0; return Ok; }
GpStatus GdipGetDpiX(GpGraphics* g, REAL* dpi) { if (dpi) *dpi = as_obj(g)->dpi_x; return Ok; }
GpStatus GdipGetDpiY(GpGraphics* g, REAL* dpi) { if (dpi) *dpi = as_obj(g)->dpi_y; return Ok; }
GpStatus GdipTransformPoints(GDIPCONST GpGraphics*, CoordinateSpace, CoordinateSpace, PointF* points, INT count) {
    // Graphics is null in the remaster's use (identity coords already applied
    // via SetWorldTransform); count path only used with an explicit matrix.
    (void)points; (void)count;
    return Ok;
}
GpStatus GdipGetWorldTransform(GDIPCONST GpGraphics* graphics, GpMatrix* matrix) {
    GObj* g = as_obj(graphics);
    if (!g || !matrix) return InvalidParameter;
    set_gdi_matrix_from_mat6(matrix, g->transform);
    return Ok;
}
GpStatus GdipSetWorldTransform(GpGraphics* graphics, GDIPCONST GpMatrix* matrix) {
    GObj* g = as_obj(graphics);
    if (!g || !matrix) return InvalidParameter;
    g->transform = mat6_of_gdi(matrix);
    return Ok;
}
GpStatus GdipMultiplyWorldTransform(GpGraphics* graphics, GDIPCONST GpMatrix* matrix, MatrixOrder order) {
    GObj* g = as_obj(graphics);
    if (!g || !matrix) return InvalidParameter;
    const Mat6 m = mat6_of_gdi(matrix);
    g->transform = order == MatrixOrderPrepend ? mul6(m, g->transform) : mul6(g->transform, m);
    return Ok;
}
GpStatus GdipTranslateWorldTransform(GpGraphics* graphics, REAL dx, REAL dy, MatrixOrder order) {
    GObj* g = as_obj(graphics);
    if (!g) return InvalidParameter;
    const Mat6 t{1, 0, 0, 1, dx, dy};
    g->transform = order == MatrixOrderPrepend ? mul6(t, g->transform) : mul6(g->transform, t);
    return Ok;
}
GpStatus GdipScaleWorldTransform(GpGraphics* graphics, REAL sx, REAL sy, MatrixOrder order) {
    GObj* g = as_obj(graphics);
    if (!g) return InvalidParameter;
    const Mat6 t{sx, 0, 0, sy, 0, 0};
    g->transform = order == MatrixOrderPrepend ? mul6(t, g->transform) : mul6(g->transform, t);
    return Ok;
}
GpStatus GdipRotateWorldTransform(GpGraphics* graphics, REAL angle, MatrixOrder order) {
    GObj* g = as_obj(graphics);
    if (!g) return InvalidParameter;
    const float rad = angle * 3.14159265f / 180.f;
    const float c = std::cos(rad), s = std::sin(rad);
    const Mat6 t{c, s, -s, c, 0, 0};
    g->transform = order == MatrixOrderPrepend ? mul6(t, g->transform) : mul6(g->transform, t);
    return Ok;
}
GpStatus GdipResetWorldTransform(GpGraphics* graphics) {
    GObj* g = as_obj(graphics);
    if (!g) return InvalidParameter;
    g->transform = Mat6{};
    return Ok;
}
GpStatus GdipSaveGraphics(GpGraphics* graphics, GraphicsState* state) {
    GObj* g = as_obj(graphics);
    if (!g || !state) return InvalidParameter;
    SavedState saved;
    saved.transform = g->transform;
    saved.clip = g->clip; saved.has_clip = g->has_clip;
    saved.has_clip_path = g->has_clip_path; saved.clip_path = g->clip_path;
    saved.smoothing = g->smoothing; saved.interp = g->interp;
    saved.pixel_offset = g->pixel_offset; saved.comp = g->comp; saved.text_hint = g->text_hint;
    *state = alloc_saved_state(std::move(saved)); // [linux-port] DWORD id registry (GraphicsState is DWORD, not a pointer)
    return Ok;
}
GpStatus GdipRestoreGraphics(GpGraphics* graphics, GraphicsState state) {
    GObj* g = as_obj(graphics);
    if (!g) return InvalidParameter;
    SavedState saved;
    if (!take_saved_state(state, saved)) return InvalidParameter;
    g->transform = saved.transform;
    g->clip = saved.clip; g->has_clip = saved.has_clip;
    g->has_clip_path = saved.has_clip_path; g->clip_path = std::move(saved.clip_path);
    g->smoothing = saved.smoothing; g->interp = saved.interp;
    g->pixel_offset = saved.pixel_offset; g->comp = saved.comp; g->text_hint = saved.text_hint;
    sync_graphics_transform(g);
    apply_graphics_clip(g);
    return Ok;
}
GpStatus GdipBeginContainer(GpGraphics* graphics, GDIPCONST RectF* dstrect, GDIPCONST RectF* srcrect, Unit, GraphicsContainer* state) {
    (void)dstrect; (void)srcrect;
    GraphicsState saved = 0;
    const GpStatus st = GdipSaveGraphics(graphics, &saved);
    if (state) *state = GraphicsContainer(saved);
    return st;
}
GpStatus GdipBeginContainerI(GpGraphics* graphics, GDIPCONST Rect* dstrect, GDIPCONST Rect* srcrect, Unit unit, GraphicsContainer* state) {
    const RectF d = dstrect ? RectF(float(dstrect->X), float(dstrect->Y), float(dstrect->Width), float(dstrect->Height)) : RectF(0,0,0,0);
    const RectF s = srcrect ? RectF(float(srcrect->X), float(srcrect->Y), float(srcrect->Width), float(srcrect->Height)) : RectF(0,0,0,0);
    return GdipBeginContainer(graphics, &d, &s, unit, state);
}
GpStatus GdipBeginContainer2(GpGraphics* graphics, GraphicsContainer* state) {
    return GdipBeginContainer(graphics, nullptr, nullptr, UnitPixel, state);
}
GpStatus GdipEndContainer(GpGraphics* graphics, GraphicsContainer state) {
    return GdipRestoreGraphics(graphics, GraphicsState(state));
}
GpStatus GdipSetClipRect(GpGraphics* graphics, GDIPCONST RectF* rect) {
    GObj* g = as_obj(graphics);
    if (!g || !rect) return InvalidParameter;
    g->clip = *rect; g->has_clip = true; g->has_clip_path = false;
    apply_graphics_clip(g); // [linux-port] native Cairo clip in current user space
    return Ok;
}
void apply_matrix_to_path(PortPathData& path, const Mat6& m); // [linux-port] fwd (defined in drawing helpers)
GpStatus GdipSetClipPath(GpGraphics* graphics, GDIPCONST GpPath* path, CombineMode) {
    GObj* g = as_obj(graphics);
    GObj* p = as_obj(path);
    if (!g || !p) return InvalidParameter;
    g->clip_path = p->path;
    apply_matrix_to_path(g->clip_path, g->transform); // [linux-port] freeze clip in device space (GDI+ semantics)
    g->has_clip_path = true;
    g->has_clip = false;
    apply_graphics_clip(g); // [linux-port] real path clip (was: full-rect approximation)
    return Ok;
}
GpStatus GdipResetClip(GpGraphics* graphics) {
    GObj* g = as_obj(graphics);
    if (!g) return InvalidParameter;
    g->has_clip = false;
    g->has_clip_path = false;
    if (cairo_t* cr = ensure_graphics_cr(g)) cairo_reset_clip(cr);
    return Ok;
}
GpStatus GdipGetClipBounds(GDIPCONST GpGraphics* graphics, RectF* rect) {
    GObj* g = as_obj(graphics);
    if (!g || !rect) return InvalidParameter;
    *rect = g->has_clip ? g->clip : RectF(0, 0, 1e9f, 1e9f);
    return Ok;
}
GpStatus GdipGetClip(GDIPCONST GpGraphics* graphics, GpRegion*) { (void)graphics; return Ok; }
GpStatus GdipFlush(GpGraphics* graphics, FlushIntention) {
    GObj* g = as_obj(graphics);
    if (g && g->target) flush_bitmap(as_obj(g->target));
    return Ok;
}
GpStatus GdipClear(GpGraphics* graphics, ARGB color) {
    GObj* g = as_obj(graphics);
    GObj* b = g ? as_obj(g->target) : nullptr;
    if (!b) return InvalidParameter;
    const std::uint32_t v = color;
    std::uint8_t* px = bitmap_pixels(b);
    for (int y = 0; y < b->bh; ++y) for (int x = 0; x < b->bw; ++x)
        std::memcpy(px + std::size_t(y) * std::size_t(bitmap_stride(b)) + std::size_t(x) * 4, &v, 4);
    return Ok;
}

// ---------- drawing helpers ----------
namespace {
GObj* graphics_target(GpGraphics* g) { GObj* o = as_obj(g); return o && o->target ? as_obj(o->target) : nullptr; }
const RectF* clip_of(GObj* g) { return g && g->has_clip ? &g->clip : nullptr; }
bool in_clip_pub(const RectF* clip, float x, float y) {
    return !clip || (x >= clip->X && y >= clip->Y && x < clip->X + clip->Width && y < clip->Y + clip->Height);
}
void apply_matrix_to_path(PortPathData& path, const Mat6& m) {
    for (auto& s : path.segs) {
        s.a = xform_point(m, s.a);
        s.b = xform_point(m, s.b);
        s.c = xform_point(m, s.c);
    }
}
}  // namespace

GpStatus GdipDrawEllipse(GpGraphics* graphics, GDIPCONST GpPen* pen, REAL x, REAL y, REAL width, REAL height) {
    GObj* g = as_obj(graphics); GObj* p = as_obj(pen);
    GObj* t = graphics_target(graphics);
    if (!g || !p || !t) return InvalidParameter;
    PortPathData path;
    const int steps = 48;
    for (int i = 0; i <= steps; ++i) {
        const float a = float(i) / steps * 6.2831853f;
        Seg s;
        s.type = i == 0 ? 0 : 1;
        s.a = {x + width * 0.5f + std::cos(a) * width * 0.5f, y + height * 0.5f + std::sin(a) * height * 0.5f};
        path.segs.push_back(s);
    }
    return stroke_with_pen_cairo(g, p, path);
}
GpStatus GdipFillEllipse(GpGraphics* graphics, GDIPCONST GpBrush* brush, REAL x, REAL y, REAL width, REAL height) {
    GObj* g = as_obj(graphics);
    GObj* t = graphics_target(graphics);
    if (!g || !t) return InvalidParameter;
    PortPathData path;
    const int steps = 48;
    for (int i = 0; i <= steps; ++i) {
        const float a = float(i) / steps * 6.2831853f;
        Seg s;
        s.type = i == 0 ? 0 : 1;
        s.a = {x + width * 0.5f + std::cos(a) * width * 0.5f, y + height * 0.5f + std::sin(a) * height * 0.5f};
        path.segs.push_back(s);
    }
    return fill_with_brush_cairo(g, const_cast<GpBrush*>(brush), path, true);
}
GpStatus GdipDrawRectangle(GpGraphics* graphics, GDIPCONST GpPen* pen, REAL x, REAL y, REAL width, REAL height) {
    GObj* g = as_obj(graphics); GObj* p = as_obj(pen);
    GObj* t = graphics_target(graphics);
    if (!g || !p || !t) return InvalidParameter;
    PortPathData path;
    const Seg pts[] = {{0, {x, y}}, {1, {x + width, y}}, {1, {x + width, y + height}}, {1, {x, y + height}}, {1, {x, y}}};
    for (auto& s : pts) path.segs.push_back(s);
    return stroke_with_pen_cairo(g, p, path);
}
GpStatus GdipFillRectangle(GpGraphics* graphics, GDIPCONST GpBrush* brush, REAL x, REAL y, REAL width, REAL height) {
    GObj* g = as_obj(graphics);
    GObj* t = graphics_target(graphics);
    if (!g || !t) return InvalidParameter;
    PortPathData path;
    const Seg pts[] = {{0, {x, y}}, {1, {x + width, y}}, {1, {x + width, y + height}}, {1, {x, y + height}}, {1, {x, y}}};
    for (auto& s : pts) path.segs.push_back(s);
    return fill_with_brush_cairo(g, const_cast<GpBrush*>(brush), path, true);
}
GpStatus GdipDrawLine(GpGraphics* graphics, GDIPCONST GpPen* pen, REAL x1, REAL y1, REAL x2, REAL y2) {
    GObj* g = as_obj(graphics); GObj* p = as_obj(pen);
    GObj* t = graphics_target(graphics);
    if (!g || !p || !t) return InvalidParameter;
    PortPathData path;
    path.segs.push_back({0, {x1, y1}});
    path.segs.push_back({1, {x2, y2}});
    return stroke_with_pen_cairo(g, p, path);
}
GpStatus GdipDrawLines(GpGraphics* graphics, GDIPCONST GpPen* pen, GDIPCONST PointF* points, INT count) {
    GObj* g = as_obj(graphics); GObj* p = as_obj(pen);
    GObj* t = graphics_target(graphics);
    if (!g || !p || !t || !points || count < 2) return InvalidParameter;
    PortPathData path;
    for (int i = 0; i < count; ++i) path.segs.push_back({i == 0 ? 0 : 1, points[i]});
    return stroke_with_pen_cairo(g, p, path);
}
GpStatus GdipFillPolygon(GpGraphics* graphics, GDIPCONST GpBrush* brush, GDIPCONST PointF* points, INT count, FillMode) {
    GObj* g = as_obj(graphics);
    GObj* t = graphics_target(graphics);
    if (!g || !t || !points || count < 2) return InvalidParameter;
    PortPathData path;
    for (int i = 0; i < count; ++i) path.segs.push_back({i == 0 ? 0 : 1, points[i]});
    return fill_with_brush_cairo(g, const_cast<GpBrush*>(brush), path, true);
}
GpStatus GdipDrawPath(GpGraphics* graphics, GDIPCONST GpPen* pen, GDIPCONST GpPath* path) {
    GObj* g = as_obj(graphics); GObj* p = as_obj(pen); GObj* t = graphics_target(graphics);
    GObj* pp = as_obj(path);
    if (!g || !p || !t || !pp) return InvalidParameter;
    PortPathData shaped = pp->path;
    return stroke_with_pen_cairo(g, p, shaped);
}
GpStatus GdipFillPath(GpGraphics* graphics, GDIPCONST GpBrush* brush, GDIPCONST GpPath* path) {
    GObj* g = as_obj(graphics);
    GObj* t = graphics_target(graphics);
    GObj* pp = as_obj(path);
    if (!g || !t || !pp) return InvalidParameter;
    PortPathData shaped = pp->path;
    return fill_with_brush_cairo(g, const_cast<GpBrush*>(brush), shaped, pp->path.winding);
}
GpStatus GdipDrawArc(GpGraphics* graphics, GDIPCONST GpPen* pen, REAL x, REAL y, REAL width, REAL height, REAL start_angle, REAL sweep_angle) {
    GObj* g = as_obj(graphics); GObj* p = as_obj(pen);
    GObj* t = graphics_target(graphics);
    if (!g || !p || !t) return InvalidParameter;
    PortPathData path;
    const int steps = std::max(2, int(std::fabs(sweep_angle) / 5.f));
    for (int i = 0; i <= steps; ++i) {
        const float a = (start_angle + sweep_angle * float(i) / steps) * 3.14159265f / 180.f;
        Seg s;
        s.type = i == 0 ? 0 : 1;
        s.a = {x + width * 0.5f + std::cos(a) * width * 0.5f, y + height * 0.5f + std::sin(a) * height * 0.5f};
        path.segs.push_back(s);
    }
    return stroke_with_pen_cairo(g, p, path);
}
GpStatus GdipFillPie(GpGraphics*, GDIPCONST GpBrush*, REAL, REAL, REAL, REAL, REAL, REAL) { return Ok; }
GpStatus GdipDrawBezier(GpGraphics* graphics, GDIPCONST GpPen* pen, REAL x1, REAL y1, REAL x2, REAL y2, REAL x3, REAL y3, REAL x4, REAL y4) {
    GObj* g = as_obj(graphics); GObj* p = as_obj(pen);
    GObj* t = graphics_target(graphics);
    if (!g || !p || !t) return InvalidParameter;
    PortPathData path;
    path.segs.push_back({0, {x1, y1}});
    path.segs.push_back({2, {x2, y2}, {x3, y3}, {x4, y4}});
    return stroke_with_pen_cairo(g, p, path);
}
GpStatus GdipFillBeziers(GpGraphics*, GDIPCONST GpBrush*, GDIPCONST PointF*, INT) { return Ok; }
GpStatus GdipDrawBeziers(GpGraphics*, GDIPCONST GpPen*, GDIPCONST PointF*, INT) { return Ok; }
GpStatus GdipFillRegion(GpGraphics*, GDIPCONST GpBrush*, GDIPCONST GpRegion*) { return Ok; }
GpStatus GdipDrawRegion(GpGraphics*, GDIPCONST GpPen*, GDIPCONST GpRegion*) { return Ok; }

GpStatus GdipDrawImageRectRect(GpGraphics* graphics, GpImage* image, REAL dstx, REAL dsty, REAL dstw, REAL dsth,
                               REAL srcx, REAL srcy, REAL srcw, REAL srch, Unit, GDIPCONST GpImageAttributes* attrs, DrawImageAbort, VOID*) {
    GObj* g = as_obj(graphics);
    GObj* img = as_obj(image);
    GObj* t = graphics_target(graphics);
    if (!g || !img || !t || dstw <= 0 || dsth <= 0 || srcw <= 0 || srch <= 0) return InvalidParameter;
    const GObj* at = attrs ? as_obj(attrs) : nullptr;
    if (!at || !at->has_color_matrix) { // [linux-port] Cairo blit; color-matrix case keeps the manual sampler below
        cairo_t* cr = ensure_graphics_cr(g);
        if (!cr || !ensure_bitmap_surface(img)) return GenericError;
        cairo_save(cr);
        sync_graphics_transform(g);
        cairo_rectangle(cr, dstx, dsty, dstw, dsth);
        cairo_clip(cr);
        flush_bitmap(img);
        cairo_pattern_t* pat = cairo_pattern_create_for_surface(img->surface);
        cairo_pattern_set_extend(pat, wrap_to_extend(at ? at->wrap_mode : int(WrapModeTile)));
        cairo_pattern_set_filter(pat, g->interp == int(InterpolationModeHighQualityBilinear) ? CAIRO_FILTER_BILINEAR : CAIRO_FILTER_NEAREST);
        cairo_matrix_t pm{float(srcw / dstw), 0, 0, float(srch / dsth), float(srcx), float(srcy)};
        cairo_pattern_set_matrix(pat, &pm);
        cairo_set_source(cr, pat);
        cairo_paint(cr);
        cairo_pattern_destroy(pat);
        cairo_restore(cr);
        return Ok;
    }
    const float inv_dw = img->bw ? 1.f / float(img->bw) : 0.f;
    (void)inv_dw;
    for (int dy = 0; dy < int(dsth); ++dy) {
        const float fy = srcy + (dy + 0.5f) / dsth * srch;
        if (fy < 0 || fy >= img->bh) continue;
        const int sy = std::min(img->bh - 1, std::max(0, int(std::floor(fy))));
        for (int dx = 0; dx < int(dstw); ++dx) {
            const float fx = srcx + (dx + 0.5f) / dstw * srcw;
            if (fx < 0 || fx >= img->bw) continue;
            const int sx = std::min(img->bw - 1, std::max(0, int(std::floor(fx))));
            const PointF dev = xform_point(g->transform, {dstx + dx + 0.5f, dsty + dy + 0.5f});
            const int tx = int(std::floor(dev.X)), ty = int(std::floor(dev.Y));
            if (tx < 0 || tx >= t->bw || ty < 0 || ty >= t->bh) continue;
            if (!in_clip_pub(clip_of(g), dev.X, dev.Y)) continue;
            const std::uint8_t* px = bitmap_pixels(const_cast<GObj*>(img)) + std::size_t(sy) * std::size_t(bitmap_stride(const_cast<GObj*>(img))) + std::size_t(sx) * 4;
            std::uint32_t v = 0;
            std::memcpy(&v, px, 4);  // premultiplied BGRA-normalised (bitmap_of) -> sample as ARGB for blend
            std::uint32_t argb = v; // [linux-port] BGRA bytes read as uint32 == premultiplied ARGB value
            if (at && at->has_color_matrix) {
                const float a = float((argb >> 24) & 0xFF) / 255.f;
                const float r = float((argb >> 16) & 0xFF) / 255.f;
                const float gg = float((argb >> 8) & 0xFF) / 255.f;
                const float b = float(argb & 0xFF) / 255.f;
                const float* m = at->color_matrix;
                auto app1 = [&](float v0, int row) {
                    return v0 * m[row * 5 + 0];
                };
                (void)app1;
                const float nr = r * m[0] + gg * m[5] + b * m[10] + a * m[15] + m[20];
                const float ng = r * m[1] + gg * m[6] + b * m[11] + a * m[16] + m[21];
                const float nb = r * m[2] + gg * m[7] + b * m[12] + a * m[17] + m[22];
                const float na = r * m[3] + gg * m[8] + b * m[13] + a * m[18] + m[23];
                argb = (std::uint32_t(std::clamp(na, 0.f, 1.f) * 255) << 24) |
                       (std::uint32_t(std::clamp(nr, 0.f, 1.f) * 255) << 16) |
                       (std::uint32_t(std::clamp(ng, 0.f, 1.f) * 255) << 8) |
                       std::uint32_t(std::clamp(nb, 0.f, 1.f) * 255);
            }
            std::uint8_t* dpx = bitmap_pixels(t) + std::size_t(ty) * std::size_t(bitmap_stride(t)) + std::size_t(tx) * 4;
            std::uint32_t cur = 0;
            std::memcpy(&cur, dpx, 4);
            const unsigned sa = (argb >> 24) & 0xFF;
            if (!sa) continue;
            const unsigned inv = 255 - sa;
            const std::uint32_t out =
                ((sa + (((cur >> 24) & 0xFF) * inv + 127) / 255) << 24) |
                ((((argb >> 16) & 0xFF) + (((cur >> 16) & 0xFF) * inv + 127) / 255) << 16) |
                ((((argb >> 8) & 0xFF) + (((cur >> 8) & 0xFF) * inv + 127) / 255) << 8) |
                ((argb & 0xFF) + ((cur & 0xFF) * inv + 127) / 255);
            std::memcpy(dpx, &out, 4);
        }
    }
    return Ok;
}
GpStatus GdipDrawImageRect(GpGraphics* graphics, GpImage* image, REAL x, REAL y, REAL w, REAL h) {
    GObj* img = as_obj(image);
    const int iw = img ? img->bw : 0, ih = img ? img->bh : 0;
    return GdipDrawImageRectRect(graphics, image, x, y, w, h, 0, 0, float(iw), float(ih), UnitPixel, nullptr, nullptr, nullptr);
}
GpStatus GdipDrawImagePointRect(GpGraphics* graphics, GpImage* image, PointF*, INT, GDIPCONST RectF*, Unit, GDIPCONST GpImageAttributes*, DrawImageAbort, VOID*) { return Ok; }
GpStatus GdipDrawImagePoints(GpGraphics*, GpImage*, GDIPCONST PointF*, INT) { return Ok; }
GpStatus GdipDrawImage(GpGraphics* graphics, GpImage* image, REAL x, REAL y) {
    GObj* img = as_obj(image);
    const int iw = img ? img->bw : 0, ih = img ? img->bh : 0;
    return GdipDrawImageRectRect(graphics, image, x, y, float(iw), float(ih), 0, 0, float(iw), float(ih), UnitPixel, nullptr, nullptr, nullptr);
}
GpStatus GdipDrawImageI(GpGraphics* graphics, GpImage* image, INT x, INT y) { return GdipDrawImage(graphics, image, float(x), float(y)); }
GpStatus GdipDrawImageRectI(GpGraphics* graphics, GpImage* image, INT x, INT y, INT w, INT h) {
    return GdipDrawImageRectRect(graphics, image, float(x), float(y), float(w), float(h), 0, 0, float(w), float(h), UnitPixel, nullptr, nullptr, nullptr);
}
GpStatus GdipDrawImagePointRectI(GpGraphics*, GpImage*, INT, INT, INT, INT, INT, INT, INT, INT, Unit, GDIPCONST GpImageAttributes*, DrawImageAbort, VOID*) { return Ok; }
GpStatus GdipDrawImagePointsI(GpGraphics*, GpImage*, GDIPCONST INT*, INT) { return Ok; }

// ---------- text ----------
GpStatus GdipMeasureString(GpGraphics* graphics, GDIPCONST WCHAR* string, INT length, GDIPCONST GpFont* font,
                           GDIPCONST RectF* layoutRect, GDIPCONST GpStringFormat*, RectF* boundingBox, INT* codepointsFitted, INT* linesFilled) {
    GObj* fo = as_obj(font);
    (void)graphics;
    if (!fo || !string || !boundingBox) return InvalidParameter;
    const FontObjData fd = font_data_of(fo);
    // [linux-port] Cairo toy font metrics (no -1/length games, no FreeType).
    cairo_t* scratch = cairo_create(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1));
    set_cairo_font(scratch, fd);
    const int nchars = length < 0 ? int(std::wcslen(string)) : length;
    const std::string utf8 = utf8_from_wide(string, nchars);
    cairo_text_extents_t ext{};
    cairo_text_extents(scratch, utf8.c_str(), &ext);
    cairo_font_extents_t fext{};
    cairo_font_extents(scratch, &fext);
    const float w = float(ext.x_advance);
    const float h = fo->font_size ? fo->font_size : float(fext.ascent);
    cairo_destroy(scratch);
    boundingBox->X = layoutRect ? layoutRect->X : 0.f;
    boundingBox->Y = layoutRect ? layoutRect->Y : 0.f;
    boundingBox->Width = w;
    boundingBox->Height = h;
    if (codepointsFitted) *codepointsFitted = length < 0 && string ? INT(std::wcslen(string)) : length;
    if (linesFilled) *linesFilled = 1;
    return Ok;
}
GpStatus GdipDrawString(GpGraphics* graphics, GDIPCONST WCHAR* string, INT length, GDIPCONST GpFont* font,
                        GDIPCONST PointF* origin, GDIPCONST GpStringFormat*, GDIPCONST GpBrush* brush) {
    GObj* g = as_obj(graphics);
    GObj* fo = as_obj(font);
    GObj* t = graphics_target(graphics);
    if (!g || !fo || !t || !string || !origin) return InvalidParameter;
    (void)t;
    cairo_t* cr = ensure_graphics_cr(g);
    if (!cr) return GenericError;
    sync_graphics_transform(g);
    set_cairo_font(cr, font_data_of(fo));
    cairo_pattern_t* pat = make_brush_pattern(as_obj(const_cast<GpBrush*>(brush)));
    cairo_set_source(cr, pat);
    const int nchars = length < 0 ? int(std::wcslen(string)) : length;
    const std::string utf8 = utf8_from_wide(string, nchars);
    cairo_move_to(cr, origin->X, origin->Y + cairo_font_ascent(cr));
    cairo_show_text(cr, utf8.c_str());
    cairo_pattern_destroy(pat); // [linux-port] Cairo text; origin is GDI+ top-left of line box, offset by ascent
    return Ok;
}
GpStatus GdipDrawStringI(GpGraphics* graphics, GDIPCONST WCHAR* string, INT length, GDIPCONST GpFont* font, GDIPCONST PointF* origin, GDIPCONST GpStringFormat*, GDIPCONST GpBrush* brush) {
    return GdipDrawString(graphics, string, length, font, origin, nullptr, brush);
}

// ---------- path ----------
GpStatus GdipCreatePath(FillMode fill_mode, GpPath** path) {
    if (!path) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Path);
    o->path.winding = fill_mode == FillModeWinding;
    *path = reinterpret_cast<GpPath*>(o);
    return Ok;
}
GpStatus GdipDeletePath(GpPath* path) { delete as_obj(path); return Ok; }
GpStatus GdipClonePath(GDIPCONST GpPath* path, GpPath** clone) {
    GObj* src = as_obj(path);
    if (!src || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Path);
    o->path = src->path;
    *clone = reinterpret_cast<GpPath*>(o);
    return Ok;
}
GpStatus GdipResetPath(GpPath* path) { GObj* o = as_obj(path); if (!o) return InvalidParameter; o->path.segs.clear(); return Ok; }
GpStatus GdipStartPathFigure(GpPath* path) { return Ok; }
GpStatus GdipClosePathFigure(GpPath* path) { (void)path; return Ok; }
GpStatus GdipClosePathFigures(GpPath*) { return Ok; }
GpStatus GdipSetPathFillMode(GpPath* path, FillMode mode) { GObj* o = as_obj(path); if (!o) return InvalidParameter; o->path.winding = mode == FillModeWinding; return Ok; }
GpStatus GdipGetPathFillMode(GDIPCONST GpPath* path, FillMode* mode) { GObj* o = as_obj(path); if (!o || !mode) return InvalidParameter; *mode = o->path.winding ? FillModeWinding : FillModeAlternate; return Ok; }
GpStatus GdipAddPathArc(GpPath* path, REAL x, REAL y, REAL width, REAL height, REAL start_angle, REAL sweep_angle) {
    GObj* o = as_obj(path);
    if (!o) return InvalidParameter;
    const int steps = std::max(2, int(std::fabs(sweep_angle) / 5.f));
    for (int i = 0; i <= steps; ++i) {
        const float a = (start_angle + sweep_angle * float(i) / steps) * 3.14159265f / 180.f;
        Seg s;
        s.type = i == 0 ? 0 : 1;
        s.a = {x + width * 0.5f + std::cos(a) * width * 0.5f, y + height * 0.5f + std::sin(a) * height * 0.5f};
        o->path.segs.push_back(s);
    }
    return Ok;
}
GpStatus GdipAddPathBezier(GpPath* path, REAL x1, REAL y1, REAL x2, REAL y2, REAL x3, REAL y3, REAL x4, REAL y4) {
    GObj* o = as_obj(path);
    if (!o) return InvalidParameter;
    o->path.segs.push_back({0, {x1, y1}});
    o->path.segs.push_back({2, {x2, y2}, {x3, y3}, {x4, y4}});
    return Ok;
}
GpStatus GdipAddPathBezierI(GpPath* path, INT x1, INT y1, INT x2, INT y2, INT x3, INT y3, INT x4, INT y4) { // [linux-port] integer overload used by upstream remaster UI
    return GdipAddPathBezier(path, REAL(x1), REAL(y1), REAL(x2), REAL(y2), REAL(x3), REAL(y3), REAL(x4), REAL(y4));
}
GpStatus GdipAddPathBeziers(GpPath* path, GDIPCONST PointF* points, INT count) {
    GObj* o = as_obj(path);
    if (!o || !points || count < 4) return InvalidParameter;
    for (int i = 0; i + 3 < count; i += 3) {
        o->path.segs.push_back({0, points[i]});
        o->path.segs.push_back({2, points[i + 1], points[i + 2], points[i + 3]});
    }
    return Ok;
}
GpStatus GdipAddPathEllipse(GpPath* path, REAL x, REAL y, REAL width, REAL height) {
    return GdipAddPathArc(path, x, y, width, height, 0.f, 360.f);
}
GpStatus GdipAddPathLine(GpPath* path, REAL x1, REAL y1, REAL x2, REAL y2) {
    GObj* o = as_obj(path);
    if (!o) return InvalidParameter;
    o->path.segs.push_back({0, {x1, y1}});
    o->path.segs.push_back({1, {x2, y2}});
    return Ok;
}
GpStatus GdipAddPathLine2(GpPath* path, GDIPCONST PointF* points, INT count) {
    GObj* o = as_obj(path);
    if (!o || !points || count < 1) return InvalidParameter;
    for (int i = 0; i < count; ++i) o->path.segs.push_back({i == 0 ? 0 : 1, points[i]});
    return Ok;
}
GpStatus GdipAddPathPolygon(GpPath* path, GDIPCONST PointF* points, INT count) {
    return GdipAddPathLine2(path, points, count);
}
GpStatus GdipAddPathRectangle(GpPath* path, REAL x, REAL y, REAL width, REAL height) {
    GObj* o = as_obj(path);
    if (!o) return InvalidParameter;
    o->path.segs.push_back({0, {x, y}});
    o->path.segs.push_back({1, {x + width, y}});
    o->path.segs.push_back({1, {x + width, y + height}});
    o->path.segs.push_back({1, {x, y + height}});
    o->path.segs.push_back({1, {x, y}});
    return Ok;
}
GpStatus GdipAddPathString(GpPath* path, GDIPCONST WCHAR* string, INT length, GDIPCONST GpFontFamily* family,
                           INT style, REAL em_size, GDIPCONST PointF* origin, GDIPCONST GpStringFormat*) {
    GObj* o = as_obj(path);
    GObj* fam = as_obj(family);
    if (!o || !fam || !string || !origin) return InvalidParameter;
    FontObjData fd;
    fd.family = fam->family;
    fd.style = style;
    fd.size = em_size;
    if (!fd.family) fd.family = std::make_shared<FamilyData>();
    // [linux-port] Glyph outlines via Cairo toy font path in a scratch context.
    float pen_x = origin->X;
    cairo_t* scratch = cairo_create(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1));
    set_cairo_font(scratch, fd);
    const float baseline = origin->Y + cairo_font_ascent(scratch);
    if (length < 0) length = int(std::wcslen(string));
    const std::string utf8 = utf8_from_wide(string, length);
    // Append the whole string's glyph path in one go (Cairo handles layout).
    cairo_new_path(scratch);
    cairo_move_to(scratch, pen_x, baseline);
    cairo_text_path(scratch, utf8.c_str());
    auto* fill = cairo_copy_path(scratch);
    const int n = fill ? fill->num_data : 0;
    PointF prev_pt{0, 0};
    bool have_prev = false;
    for (int i = 0; i < n;) {
        const cairo_path_data_t* d = &fill->data[i];
        if (d->header.type == CAIRO_PATH_MOVE_TO) {
            const PointF p{float(d[1].point.x), float(d[1].point.y)};
            o->path.segs.push_back(Seg{0, p, {}, {}});
            prev_pt = p; have_prev = true; i += 2;
        } else if (d->header.type == CAIRO_PATH_LINE_TO) {
            const PointF p{float(d[1].point.x), float(d[1].point.y)};
            o->path.segs.push_back(Seg{1, p, {}, {}});
            prev_pt = p; i += 2;
        } else if (d->header.type == CAIRO_PATH_CURVE_TO) {
            Seg s;
            s.type = 2;
            s.a = {float(d[1].point.x), float(d[1].point.y)};
            s.b = {float(d[2].point.x), float(d[2].point.y)};
            s.c = {float(d[3].point.x), float(d[3].point.y)};
            o->path.segs.push_back(s);
            prev_pt = s.c; i += 4;
        } else if (d->header.type == CAIRO_PATH_CLOSE_PATH) {
            if (have_prev) o->path.segs.push_back(Seg{1, prev_pt, {}, {}});
            i += 1;
        } else break;
    }
    cairo_path_destroy(fill);
    cairo_destroy(scratch);
    return Ok;
}
GpStatus GdipGetPathWorldBounds(GDIPCONST GpPath* path, RectF* bounds, GDIPCONST GpMatrix* matrix, GDIPCONST GpPen*) {
    GObj* o = as_obj(path);
    if (!o || !bounds) return InvalidParameter;
    Matrix tmp_m = to_gdi(mat6_of_gdi(matrix));
    auto poly = openusm::port_gdi::flatten(o->path, matrix ? &tmp_m : nullptr); // [linux-port] temp Matrix for raster flatten
    if (poly.empty()) { *bounds = {0, 0, 0, 0}; return Ok; }
    float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
    for (auto& p : poly) {
        if (std::isnan(p.X)) continue;
        minx = std::min(minx, p.X); maxx = std::max(maxx, p.X);
        miny = std::min(miny, p.Y); maxy = std::max(maxy, p.Y);
    }
    *bounds = {minx, miny, maxx - minx, maxy - miny};
    return Ok;
}
GpStatus GdipGetPointCount(GDIPCONST GpPath* path, INT* count) {
    GObj* o = as_obj(path);
    if (!o || !count) return InvalidParameter;
    *count = int(o->path.segs.size());
    return Ok;
}
GpStatus GdipTransformPath(GpPath* path, GDIPCONST GpMatrix* matrix) {
    GObj* o = as_obj(path);
    if (!o || !matrix) return InvalidParameter;
    apply_matrix_to_path(o->path, mat6_of_gdi(matrix));
    return Ok;
}
GpStatus GdipCombineRegionPath(GpRegion*, GpPath*, CombineMode) { return Ok; }
GpStatus GdipCreateRegionPath(GDIPCONST GpPath*, GpRegion**) { return Ok; }
GpStatus GdipCreateRegion(GpRegion** region) {
    if (!region) return InvalidParameter;
    *region = reinterpret_cast<GpRegion*>(new_obj(GObj::Kind::Region));
    return Ok;
}
GpStatus GdipDeleteRegion(GpRegion* region) { delete as_obj(region); return Ok; }
GpStatus GdipCloneRegion(GDIPCONST GpRegion* region, GpRegion** clone) {
    if (!region || !clone) return InvalidParameter;
    *clone = reinterpret_cast<GpRegion*>(new_obj(GObj::Kind::Region));
    return Ok;
}
GpStatus GdipSetRegionEmpty(GpRegion*) { return Ok; }
GpStatus GdipIsVisibleRegionEmpty(GDIPCONST GpRegion*, GpGraphics*, BOOL* result) {
    if (result) *result = TRUE;
    return Ok;
}
GpStatus GdipCombineRegionRect(GpRegion* region, GDIPCONST RectF* rect, CombineMode) {
    GObj* o = as_obj(region);
    if (!o || !rect) return InvalidParameter;
    o->region_rect = *rect;
    return Ok;
}
GpStatus GdipGetRegionBounds(GDIPCONST GpRegion* region, GDIPCONST GpGraphics*, RectF* rect) {
    GObj* o = as_obj(region);
    if (!o || !rect) return InvalidParameter;
    *rect = o->region_rect;
    return Ok;
}
GpStatus GdipGetRegionHRgn(GDIPCONST GpRegion*, GpGraphics*, HRGN*) { return Ok; }

// ---------- matrix ----------
GpStatus GdipCreateMatrix(GpMatrix** matrix) {
    if (!matrix) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Matrix);
    *matrix = reinterpret_cast<GpMatrix*>(o);
    return Ok;
}
GpStatus GdipCreateMatrix2(REAL m11, REAL m12, REAL m21, REAL m22, REAL m31, REAL m32, GpMatrix** matrix) {
    if (!matrix) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Matrix);
    o->mat = Mat6{m11, m12, m21, m22, m31, m32};
    *matrix = reinterpret_cast<GpMatrix*>(o);
    return Ok;
}
GpStatus GdipCreateMatrix3(GDIPCONST RectF* rect, GDIPCONST PointF* points, GpMatrix** matrix) {
    (void)rect; (void)points;
    if (!matrix) return InvalidParameter;
    *matrix = reinterpret_cast<GpMatrix*>(new_obj(GObj::Kind::Matrix));
    return Ok;
}
GpStatus GdipDeleteMatrix(GpMatrix* matrix) { delete as_obj(matrix); return Ok; }
GpStatus GdipCloneMatrix(GDIPCONST GpMatrix* matrix, GpMatrix** clone) {
    GObj* src = as_obj(matrix);
    if (!src || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Matrix);
    o->mat = src->mat;
    *clone = reinterpret_cast<GpMatrix*>(o);
    return Ok;
}
GpStatus GdipSetMatrixElements(GpMatrix* matrix, REAL m11, REAL m12, REAL m21, REAL m22, REAL m31, REAL m32) {
    GObj* o = as_obj(matrix);
    if (!o) return InvalidParameter;
    o->mat = Mat6{m11, m12, m21, m22, m31, m32};
    return Ok;
}
GpStatus GdipGetMatrixElements(GDIPCONST GpMatrix* matrix, REAL* elements) {
    GObj* o = as_obj(matrix);
    if (!o || !elements) return InvalidParameter;
    elements[0] = o->mat.m11; elements[1] = o->mat.m12;
    elements[2] = o->mat.m21; elements[3] = o->mat.m22;
    elements[4] = o->mat.m31; elements[5] = o->mat.m32;
    return Ok;
}
GpStatus GdipIsMatrixIdentity(GDIPCONST GpMatrix* matrix, BOOL* result) {
    GObj* o = as_obj(matrix);
    if (!o || !result) return InvalidParameter;
    *result = (o->mat.m11 == 1 && o->mat.m12 == 0 && o->mat.m21 == 0 && o->mat.m22 == 1 &&
               o->mat.m31 == 0 && o->mat.m32 == 0) ? TRUE : FALSE;
    return Ok;
}
GpStatus GdipIsMatrixInvertible(GDIPCONST GpMatrix* matrix, BOOL* result) {
    GObj* o = as_obj(matrix);
    if (!o || !result) return InvalidParameter;
    const float det = o->mat.m11 * o->mat.m22 - o->mat.m12 * o->mat.m21;
    *result = std::fabs(det) > 1e-12f ? TRUE : FALSE;
    return Ok;
}
GpStatus GdipInvertMatrix(GpMatrix* matrix) {
    GObj* o = as_obj(matrix);
    if (!o) return InvalidParameter;
    float det = 0;
    Mat6 inv;
    invert_matrix6(o->mat, det, inv);
    if (std::fabs(det) < 1e-12f) return InvalidParameter;
    o->mat = inv;
    return Ok;
}
GpStatus GdipResetMatrix(GpMatrix* matrix) { GObj* o = as_obj(matrix); if (!o) return InvalidParameter; o->mat = Mat6{}; return Ok; }
GpStatus GdipMultiplyMatrix(GpMatrix* matrix, GDIPCONST GpMatrix* by, MatrixOrder order) {
    GObj* o = as_obj(matrix);
    if (!o || !by) return InvalidParameter;
    const Mat6 m = as_obj(by)->mat;
    o->mat = order == MatrixOrderPrepend ? mul6(m, o->mat) : mul6(o->mat, m);
    return Ok;
}
GpStatus GdipTranslateMatrix(GpMatrix* matrix, REAL dx, REAL dy, MatrixOrder order) {
    GObj* o = as_obj(matrix);
    if (!o) return InvalidParameter;
    const Mat6 t{1, 0, 0, 1, dx, dy};
    o->mat = order == MatrixOrderPrepend ? mul6(t, o->mat) : mul6(o->mat, t);
    return Ok;
}
GpStatus GdipRotateMatrix(GpMatrix* matrix, REAL angle, MatrixOrder order) {
    GObj* o = as_obj(matrix);
    if (!o) return InvalidParameter;
    const float rad = angle * 3.14159265f / 180.f;
    const float c = std::cos(rad), s = std::sin(rad);
    const Mat6 t{c, s, -s, c, 0, 0};
    o->mat = order == MatrixOrderPrepend ? mul6(t, o->mat) : mul6(o->mat, t);
    return Ok;
}
GpStatus GdipScaleMatrix(GpMatrix* matrix, REAL sx, REAL sy, MatrixOrder order) {
    GObj* o = as_obj(matrix);
    if (!o) return InvalidParameter;
    const Mat6 t{sx, 0, 0, sy, 0, 0};
    o->mat = order == MatrixOrderPrepend ? mul6(t, o->mat) : mul6(o->mat, t);
    return Ok;
}
GpStatus GdipShearMatrix(GpMatrix* matrix, REAL shearX, REAL shearY, MatrixOrder order) {
    GObj* o = as_obj(matrix);
    if (!o) return InvalidParameter;
    const Mat6 t{1, shearY, shearX, 1, 0, 0};
    o->mat = order == MatrixOrderPrepend ? mul6(t, o->mat) : mul6(o->mat, t);
    return Ok;
}
GpStatus GdipTransformMatrixPoints(GDIPCONST GpMatrix* matrix, PointF* points, INT count) {
    GObj* o = as_obj(matrix);
    if (!o || !points) return InvalidParameter;
    for (int i = 0; i < count; ++i) points[i] = xform_point(o->mat, points[i]);
    return Ok;
}
GpStatus GdipVectorTransformMatrixPoints(GDIPCONST GpMatrix* matrix, PointF* points, INT count) {
    GObj* o = as_obj(matrix);
    if (!o || !points) return InvalidParameter;
    for (int i = 0; i < count; ++i) {
        const PointF p = points[i];
        points[i] = {p.X * o->mat.m11 + p.Y * o->mat.m21, p.X * o->mat.m12 + p.Y * o->mat.m22};
    }
    return Ok;
}

// ---------- pen / brush ----------
GpStatus GdipCreatePen1(ARGB color, REAL width, Unit unit, GpPen** pen) {
    if (!pen) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Pen);
    o->pen_color = color;
    o->pen_width = unit == UnitPixel ? width : width;
    *pen = reinterpret_cast<GpPen*>(o);
    return Ok;
}
GpStatus GdipCreatePen2(GpBrush* brush, REAL width, Unit, GpPen** pen) {
    GObj* b = as_obj(brush);
    if (!b || !pen) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Pen);
    o->pen_color = b->solid;
    o->pen_width = width;
    *pen = reinterpret_cast<GpPen*>(o);
    return Ok;
}
GpStatus GdipDeletePen(GpPen* pen) { delete as_obj(pen); return Ok; }
GpStatus GdipClonePen(GDIPCONST GpPen* pen, GpPen** clone) {
    GObj* src = as_obj(pen);
    if (!src || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Pen);
    o->pen_width = src->pen_width; o->pen_color = src->pen_color;
    o->pen_join = src->pen_join; o->pen_cap_start = src->pen_cap_start;
    o->pen_cap_end = src->pen_cap_end; o->pen_dash_style = src->pen_dash_style;
    *clone = reinterpret_cast<GpPen*>(o);
    return Ok;
}
GpStatus GdipSetPenWidth(GpPen* pen, REAL width) { GObj* o = as_obj(pen); if (!o) return InvalidParameter; o->pen_width = width; return Ok; }
GpStatus GdipGetPenWidth(GDIPCONST GpPen* pen, REAL* width) { GObj* o = as_obj(pen); if (!o || !width) return InvalidParameter; *width = o->pen_width; return Ok; }
GpStatus GdipSetPenColor(GpPen* pen, ARGB color) { GObj* o = as_obj(pen); if (!o) return InvalidParameter; o->pen_color = color; return Ok; }
GpStatus GdipGetPenColor(GDIPCONST GpPen* pen, ARGB* color) { GObj* o = as_obj(pen); if (!o || !color) return InvalidParameter; *color = o->pen_color; return Ok; }
GpStatus GdipSetPenLineCap197819(GpPen* pen, LineCap start_cap, LineCap end_cap, DashCap dash_cap) {
    GObj* o = as_obj(pen);
    if (!o) return InvalidParameter;
    o->pen_cap_start = int(start_cap);
    o->pen_cap_end = int(end_cap);
    (void)dash_cap;
    return Ok;
}
GpStatus GdipSetPenDashStyle(GpPen* pen, DashStyle style) { GObj* o = as_obj(pen); if (!o) return InvalidParameter; o->pen_dash_style = int(style); return Ok; }
GpStatus GdipGetPenDashStyle(GDIPCONST GpPen* pen, DashStyle* style) { GObj* o = as_obj(pen); if (!o || !style) return InvalidParameter; *style = DashStyle(o->pen_dash_style); return Ok; }
GpStatus GdipSetPenDashOffset(GpPen*, REAL) { return Ok; }
GpStatus GdipGetPenDashOffset(GDIPCONST GpPen*, REAL* offset) { if (offset) *offset = 0; return Ok; }
GpStatus GdipGetPenDashCap197819(GDIPCONST GpPen*, DashCap*) { return Ok; }
GpStatus GdipSetPenLineJoin(GpPen* pen, LineJoin join) { GObj* o = as_obj(pen); if (!o) return InvalidParameter; o->pen_join = int(join); return Ok; }
GpStatus GdipGetPenLineJoin(GDIPCONST GpPen* pen, LineJoin* join) { GObj* o = as_obj(pen); if (!o || !join) return InvalidParameter; *join = LineJoin(o->pen_join); return Ok; }
GpStatus GdipGetPenFillBackground(GDIPCONST GpPen*, ARGB*) { return Ok; }
GpStatus GdipGetPenBrush(GDIPCONST GpPen* pen, GpBrush** brush) {
    GObj* p = as_obj(pen);
    if (!p || !brush) return InvalidParameter;
    GObj* b = new_obj(GObj::Kind::Brush);
    b->solid = p->pen_color;
    *brush = reinterpret_cast<GpBrush*>(b);
    return Ok;
}
GpStatus GdipSetPenBrushFill(GpPen* pen, GDIPCONST GpBrush* brush) {
    GObj* p = as_obj(pen);
    GObj* b = as_obj(brush);
    if (!p || !b) return InvalidParameter;
    p->pen_color = b->solid;
    return Ok;
}
GpStatus GdipSetPenAlignment(GpPen*, PenAlignment) { return Ok; }
GpStatus GdipGetPenAlignment(GDIPCONST GpPen*, PenAlignment*) { return Ok; }
GpStatus GdipSetPenCompoundArray(GpPen*, GDIPCONST REAL*, INT) { return Ok; }
GpStatus GdipGetPenCompoundCount(GDIPCONST GpPen*, INT*) { return Ok; }
GpStatus GdipGetPenCompoundArray(GDIPCONST GpPen*, REAL*, INT) { return Ok; }
GpStatus GdipSetPenDashArray(GpPen*, REAL*, INT) { return Ok; }
GpStatus GdipGetPenDashCount(GDIPCONST GpPen*, INT*) { return Ok; }
GpStatus GdipGetPenDashArray(GDIPCONST GpPen*, REAL*, INT) { return Ok; }
GpStatus GdipSetPenCustomStartCap(GpPen*, GpCustomLineCap*) { return Ok; }
GpStatus GdipGetPenCustomStartCap(GDIPCONST GpPen*, GpCustomLineCap**) { return Ok; }
GpStatus GdipSetPenCustomEndCap(GpPen*, GpCustomLineCap*) { return Ok; }
GpStatus GdipGetPenCustomEndCap(GDIPCONST GpPen*, GpCustomLineCap**) { return Ok; }
GpStatus GdipSetPenDashPattern(GpPen*, REAL*, INT) { return Ok; }
GpStatus GdipSetPenTransform(GpPen*, GDIPCONST GpMatrix*) { return Ok; }
GpStatus GdipGetPenTransform(GDIPCONST GpPen*, GpMatrix*) { return Ok; }
GpStatus GdipGetPenUnit(GDIPCONST GpPen*, Unit*) { return Ok; }
GpStatus GdipGetPenMiterLimit(GDIPCONST GpPen*, REAL*) { return Ok; }
GpStatus GdipSetPenMiterLimit(GpPen*, REAL) { return Ok; }
GpStatus GdipSetPenMiterLimit197819(GpPen*, REAL) { return Ok; }
GpStatus GdipCreateSolidFill(ARGB color, GpSolidFill** brush) {
    if (!brush) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = 0;
    o->solid = color;
    *brush = reinterpret_cast<GpSolidFill*>(o);
    return Ok;
}
GpStatus GdipDeleteBrush(GpBrush* brush) { delete as_obj(brush); return Ok; }
GpStatus GdipCloneBrush(GpBrush* brush, GpBrush** clone) {
    GObj* src = as_obj(brush);
    if (!src || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = src->brush_kind; o->solid = src->solid;
    o->grad_colors = src->grad_colors; o->grad_positions = src->grad_positions;
    o->grad_p1 = src->grad_p1; o->grad_p2 = src->grad_p2; o->grad_wrap = src->grad_wrap;
    o->texture_image = src->texture_image; o->texture_wrap = src->texture_wrap; o->texture_matrix = src->texture_matrix;
    *clone = reinterpret_cast<GpBrush*>(o);
    return Ok;
}
GpStatus GdipGetBrushType(GDIPCONST GpBrush* brush, BrushType* type) {
    GObj* b = as_obj(brush);
    if (!b || !type) return InvalidParameter;
    *type = b->brush_kind == 1 ? BrushTypeLinearGradient : b->brush_kind == 2 ? BrushTypePathGradient
            : b->brush_kind == 3 ? BrushTypeTextureFill : BrushTypeSolidColor;
    return Ok;
}
GpStatus GdipCreateLineBrush(GDIPCONST GpPointF* point1, GDIPCONST GpPointF* point2, ARGB color1, ARGB color2, WrapMode wrap_mode, GpLineGradient** brush) {
    if (!point1 || !point2 || !brush) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = 1;
    o->grad_p1 = *point1;
    o->grad_p2 = *point2;
    o->grad_colors = {color1, color2};
    o->grad_positions = {0.f, 1.f};
    o->grad_wrap = int(wrap_mode);
    *brush = reinterpret_cast<GpLineGradient*>(o);
    return Ok;
}
GpStatus GdipCreateLineBrushI(GDIPCONST GpPoint* point1, GDIPCONST GpPoint* point2, ARGB color1, ARGB color2, WrapMode wrap_mode, GpLineGradient** brush) {
    const PointF p1(float(point1->X), float(point1->Y)), p2(float(point2->X), float(point2->Y));
    return GdipCreateLineBrush(&p1, &p2, color1, color2, wrap_mode, brush);
}
GpStatus GdipDeleteLineBrush(GpLineGradient* brush) { return GdipDeleteBrush(reinterpret_cast<GpBrush*>(brush)); }
GpStatus GdipGetLineColors(GDIPCONST GpLineGradient* brush, ARGB* colors) {
    GObj* b = as_obj(brush);
    if (!b || !colors) return InvalidParameter;
    colors[0] = b->grad_colors.size() > 0 ? b->grad_colors[0] : 0xFF000000;
    colors[1] = b->grad_colors.size() > 1 ? b->grad_colors[1] : 0xFFFFFFFF;
    return Ok;
}
GpStatus GdipSetLineColors(GpLineGradient* brush, GDIPCONST ARGB* colors) {
    GObj* b = as_obj(brush);
    if (!b || !colors) return InvalidParameter;
    b->grad_colors = {colors[0], colors[1]};
    if (b->grad_positions.size() < 2) b->grad_positions = {0.f, 1.f};
    return Ok;
}
GpStatus GdipSetLinePresetBlend(GpLineGradient* brush, GDIPCONST ARGB* preset_colors, GDIPCONST REAL* preset_positions, INT count) {
    GObj* b = as_obj(brush);
    if (!b || !preset_colors || !preset_positions || count < 1) return InvalidParameter;
    b->grad_colors.assign(preset_colors, preset_colors + count);
    b->grad_positions.assign(preset_positions, preset_positions + count);
    return Ok;
}
GpStatus GdipGetLinePresetBlend(GDIPCONST GpLineGradient*, ARGB*, REAL*, INT) { return Ok; }
GpStatus GdipGetLinePresetBlendCount(GDIPCONST GpLineGradient*, INT* count) {
    if (!count) return InvalidParameter;
    *count = 0;
    return Ok;
}
GpStatus GdipSetLineSigmaBlend(GpLineGradient*, REAL, REAL) { return Ok; }
GpStatus GdipGetLineSigmaBlend(GDIPCONST GpLineGradient*, REAL*, REAL*) { return Ok; }
GpStatus GdipSetLineBlend(GpLineGradient* brush, GDIPCONST REAL* blend_factors, GDIPCONST REAL* blend_positions, INT count) {
    (void)brush; (void)blend_factors; (void)blend_positions; (void)count;
    return Ok; // [linux-port] blend factors not applied; preset stops used instead
}
GpStatus GdipGetLineBlend(GDIPCONST GpLineGradient*, REAL*, REAL*, INT) { return Ok; }
GpStatus GdipGetLineBlendCount(GDIPCONST GpLineGradient*, INT* count) { if (count) *count = 0; return Ok; }
GpStatus GdipSetLineWrapMode(GpLineGradient* brush, WrapMode wrap_mode) { GObj* b = as_obj(brush); if (!b) return InvalidParameter; b->grad_wrap = int(wrap_mode); return Ok; }
GpStatus GdipGetLineWrapMode(GDIPCONST GpLineGradient* brush, WrapMode* wrap_mode) { GObj* b = as_obj(brush); if (!b || !wrap_mode) return InvalidParameter; *wrap_mode = WrapMode(b->grad_wrap); return Ok; }
GpStatus GdipGetLineRect(GDIPCONST GpLineGradient* brush, RectF* rect) {
    GObj* b = as_obj(brush);
    if (!b || !rect) return InvalidParameter;
    *rect = {std::min(b->grad_p1.X, b->grad_p2.X), std::min(b->grad_p1.Y, b->grad_p2.Y),
             std::fabs(b->grad_p2.X - b->grad_p1.X), std::fabs(b->grad_p2.Y - b->grad_p1.Y)};
    return Ok;
}
GpStatus GdipGetLineTransform(GDIPCONST GpLineGradient* brush, GpMatrix*) {
    GObj* b = as_obj(brush);
    return b ? Ok : InvalidParameter;
}
GpStatus GdipSetLineTransform(GpLineGradient*, GDIPCONST GpMatrix*) { return Ok; }
GpStatus GdipResetLineTransform(GpLineGradient*) { return Ok; }
GpStatus GdipMultiplyLineTransform(GpLineGradient*, GDIPCONST GpMatrix*, MatrixOrder) { return Ok; }
GpStatus GdipTranslateLineTransform(GpLineGradient*, REAL, REAL, MatrixOrder) { return Ok; }
GpStatus GdipRotateLineTransform(GpLineGradient*, REAL, MatrixOrder) { return Ok; }
GpStatus GdipScaleLineTransform(GpLineGradient*, REAL, REAL, MatrixOrder) { return Ok; }
GpStatus GdipCreatePathGradient(GDIPCONST GpPointF* points, INT count, WrapMode wrap_mode, GpPathGradient** brush) {
    (void)points; (void)count; (void)wrap_mode;
    if (!brush) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = 2;
    *brush = reinterpret_cast<GpPathGradient*>(o);
    return Ok;
}
GpStatus GdipCreatePathGradientI(GDIPCONST GpPoint* points, INT count, WrapMode wrap_mode, GpPathGradient** brush) {
    (void)points; (void)count; (void)wrap_mode;
    if (!brush) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = 2;
    *brush = reinterpret_cast<GpPathGradient*>(o);
    return Ok;
}
GpStatus GdipCreatePathGradientFromBrush(GDIPCONST GpBrush* brush, GpPathGradient** gradient_brush) {
    (void)brush;
    if (!gradient_brush) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = 2;
    *gradient_brush = reinterpret_cast<GpPathGradient*>(o);
    return Ok;
}
GpStatus GdipDeletePathGradient(GpPathGradient* brush) { return GdipDeleteBrush(reinterpret_cast<GpBrush*>(brush)); }
GpStatus GdipGetPathGradientCenterColor(GDIPCONST GpPathGradient* brush, ARGB* color) {
    GObj* b = as_obj(brush);
    if (!b || !color) return InvalidParameter;
    *color = b->grad_colors.empty() ? 0xFFFFFFFF : b->grad_colors[0];
    return Ok;
}
GpStatus GdipSetPathGradientCenterColor(GpPathGradient* brush, ARGB color) {
    GObj* b = as_obj(brush);
    if (!b) return InvalidParameter;
    if (b->grad_colors.empty()) b->grad_colors.push_back(color);
    else b->grad_colors[0] = color;
    if (b->grad_positions.empty()) b->grad_positions = {0.f, 1.f};
    return Ok;
}
GpStatus GdipSetPathGradientSurroundColorsWithCounts(GpPathGradient* brush, GDIPCONST ARGB* colors, INT* count) {
    GObj* b = as_obj(brush);
    if (!b || !colors || !count) return InvalidParameter;
    b->grad_colors.assign(colors, colors + *count);
    b->brush_kind = 1;
    if (b->grad_positions.size() < 2) b->grad_positions = {0.f, 1.f};
    return Ok;
}
GpStatus GdipCreateTexture(GpImage* image, WrapMode wrap_mode, GpTexture** brush) {
    GObj* img = as_obj(image);
    if (!img || !brush) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = 3;
    o->texture_image = reinterpret_cast<GpBitmap*>(image);
    o->texture_wrap = int(wrap_mode);
    *brush = reinterpret_cast<GpTexture*>(o);
    return Ok;
}
GpStatus GdipDeleteTexture(GpTexture* brush) { return GdipDeleteBrush(reinterpret_cast<GpBrush*>(brush)); }
GpStatus GdipGetTextureTransform(GDIPCONST GpTexture* brush, GpMatrix* matrix) {
    GObj* b = as_obj(brush);
    if (!b || !matrix) return InvalidParameter;
    set_gdi_matrix_from_mat6(matrix, b->texture_matrix);
    return Ok;
}
GpStatus GdipSetTextureTransform(GpTexture* brush, GDIPCONST GpMatrix* matrix) {
    GObj* b = as_obj(brush);
    if (!b || !matrix) return InvalidParameter;
    b->texture_matrix = mat6_of_gdi(matrix);
    return Ok;
}
GpStatus GdipResetTextureTransform(GpTexture* brush) { GObj* b = as_obj(brush); if (!b) return InvalidParameter; b->texture_matrix = Mat6{}; return Ok; }
GpStatus GdipMultiplyTextureTransform(GpTexture* brush, GDIPCONST GpMatrix* matrix, MatrixOrder order) {
    GObj* b = as_obj(brush);
    if (!b || !matrix) return InvalidParameter;
    const Mat6 m = mat6_of_gdi(matrix);
    b->texture_matrix = order == MatrixOrderPrepend ? mul6(m, b->texture_matrix) : mul6(b->texture_matrix, m);
    return Ok;
}
GpStatus GdipTranslateTextureTransform(GpTexture* brush, REAL dx, REAL dy, MatrixOrder order) {
    GObj* b = as_obj(brush);
    if (!b) return InvalidParameter;
    const Mat6 t{1, 0, 0, 1, dx, dy};
    b->texture_matrix = order == MatrixOrderPrepend ? mul6(t, b->texture_matrix) : mul6(b->texture_matrix, t);
    return Ok;
}
GpStatus GdipRotateTextureTransform(GpTexture* brush, REAL angle, MatrixOrder order) {
    GObj* b = as_obj(brush);
    if (!b) return InvalidParameter;
    const float rad = angle * 3.14159265f / 180.f;
    const float c = std::cos(rad), s = std::sin(rad);
    const Mat6 t{c, s, -s, c, 0, 0};
    b->texture_matrix = order == MatrixOrderPrepend ? mul6(t, b->texture_matrix) : mul6(b->texture_matrix, t);
    return Ok;
}
GpStatus GdipScaleTextureTransform(GpTexture* brush, REAL sx, REAL sy, MatrixOrder order) {
    GObj* b = as_obj(brush);
    if (!b) return InvalidParameter;
    const Mat6 t{sx, 0, 0, sy, 0, 0};
    b->texture_matrix = order == MatrixOrderPrepend ? mul6(t, b->texture_matrix) : mul6(b->texture_matrix, t);
    return Ok;
}
GpStatus GdipGetTextureWrapMode(GDIPCONST GpTexture* brush, WrapMode* wrap_mode) {
    GObj* b = as_obj(brush);
    if (!b || !wrap_mode) return InvalidParameter;
    *wrap_mode = WrapMode(b->texture_wrap);
    return Ok;
}
GpStatus GdipSetTextureWrapMode(GpTexture* brush, WrapMode wrap_mode) {
    GObj* b = as_obj(brush);
    if (!b) return InvalidParameter;
    b->texture_wrap = int(wrap_mode);
    return Ok;
}
GpStatus GdipGetTextureImage(GDIPCONST GpTexture* brush, GpImage** image) {
    GObj* b = as_obj(brush);
    if (!b || !image) return InvalidParameter;
    *image = reinterpret_cast<GpImage*>(b->texture_image);
    return Ok;
}
GpStatus GdipCreateHatchBrush(HatchStyle, ARGB foreground, ARGB background, GpHatch** brush) {
    if (!brush) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Brush);
    o->brush_kind = 4;
    o->solid = foreground;
    o->grad_colors = {foreground, background};
    *brush = reinterpret_cast<GpHatch*>(o);
    return Ok;
}

// ---------- font ----------
GpStatus GdipCreateFontFamilyFromName(GDIPCONST WCHAR* name, GpFontCollection* collection, GpFontFamily** family) {
    (void)collection;
    if (!family) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Family);
    o->family = std::make_shared<FamilyData>();
    o->family->name = narrow_stub(name ? name : L"").empty() ? std::string{"sans"} : [&] {
        std::string s = narrow_stub(name);
        for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        return s;
    }();
    o->family->shared = openusm::port_gdi::load_ttf_for(o->family->name);
    *family = reinterpret_cast<GpFontFamily*>(o);
    return Ok;
}
GpStatus GdipDeleteFontFamily(GpFontFamily* family) { delete as_obj(family); return Ok; }
GpStatus GdipCloneFontFamily(GDIPCONST GpFontFamily* family, GpFontFamily** clone) {
    GObj* src = as_obj(family);
    if (!src || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Family);
    o->family = src->family;
    *clone = reinterpret_cast<GpFontFamily*>(o);
    return Ok;
}
GpStatus GdipIsStyleAvailable(GDIPCONST GpFontFamily* family, INT style, BOOL* result) {
    GObj* f = as_obj(family);
    if (!f || !result) return InvalidParameter;
    (void)style;
    *result = TRUE;
    return Ok;
}
GpStatus GdipGetEmHeight(GDIPCONST GpFontFamily* family, INT style, UINT16* height) {
    GObj* f = as_obj(family);
    if (!f || !height) return InvalidParameter;
    (void)style;
    *height = UINT16(1000);
    return Ok;
}
GpStatus GdipGetCellAscent(GDIPCONST GpFontFamily* family, INT style, UINT16* ascent) {
    GObj* f = as_obj(family);
    if (!f || !ascent) return InvalidParameter;
    (void)style;
    *ascent = UINT16(800);
    return Ok;
}
GpStatus GdipGetCellDescent(GDIPCONST GpFontFamily* family, INT style, UINT16* descent) {
    GObj* f = as_obj(family);
    if (!f || !descent) return InvalidParameter;
    (void)style;
    *descent = UINT16(200);
    return Ok;
}
GpStatus GdipGetLineSpacing(GDIPCONST GpFontFamily* family, INT style, UINT16* spacing) {
    GObj* f = as_obj(family);
    if (!f || !spacing) return InvalidParameter;
    (void)style;
    *spacing = UINT16(1000);
    return Ok;
}
GpStatus GdipGetFamilyName(GDIPCONST GpFontFamily* family, WCHAR* name, LANGID) {
    GObj* f = as_obj(family);
    if (!f || !name) return InvalidParameter;
    // Return the requested key; callers only compare non-empty.
    const std::string& s = f->family ? f->family->name : std::string{};
    std::size_t i = 0;
    for (; i < s.size() && i < 32; ++i) name[i] = wchar_t(static_cast<unsigned char>(s[i]));
    name[i] = 0;
    return Ok;
}
GpStatus GdipCreateFont(GDIPCONST GpFontFamily* family, REAL em_size, INT style, Unit unit, GpFont** font) {
    GObj* fam = as_obj(family);
    if (!fam || !font) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Font);
    o->family = fam->family;
    o->font_style = style;
    o->font_size = unit == UnitPixel ? em_size : em_size * 96.f / 72.f;
    *font = reinterpret_cast<GpFont*>(o);
    return Ok;
}
GpStatus GdipCreateFontFromLogfontW(HDC, GDIPCONST LOGFONTW*, GpFont** font) {
    if (!font) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Font);
    o->family = std::make_shared<FamilyData>();
    o->family->name = "sans";
    o->family->shared = openusm::port_gdi::load_ttf_for("sans");
    o->font_size = 12.f;
    *font = reinterpret_cast<GpFont*>(o);
    return Ok;
}
GpStatus GdipCreateFontFromHfont(HFONT, GpFont** font) {
    if (!font) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Font);
    o->family = std::make_shared<FamilyData>();
    o->family->name = "sans";
    o->family->shared = openusm::port_gdi::load_ttf_for("sans");
    o->font_size = 12.f;
    *font = reinterpret_cast<GpFont*>(o);
    return Ok;
}
GpStatus GdipDeleteFont(GpFont* font) { delete as_obj(font); return Ok; }
GpStatus GdipCloneFont(GDIPCONST GpFont* font, GpFont** clone) {
    GObj* src = as_obj(font);
    if (!src || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Font);
    o->family = src->family;
    o->font_style = src->font_style;
    o->font_size = src->font_size;
    *clone = reinterpret_cast<GpFont*>(o);
    return Ok;
}
GpStatus GdipGetFamily(GDIPCONST GpFont* font, GpFontFamily** family) {
    GObj* src = as_obj(font);
    if (!src || !family) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::Family);
    o->family = src->family;
    *family = reinterpret_cast<GpFontFamily*>(o);
    return Ok;
}
GpStatus GdipGetFontSize(GDIPCONST GpFont* font, REAL* size) {
    GObj* o = as_obj(font);
    if (!o || !size) return InvalidParameter;
    *size = o->font_size;
    return Ok;
}
GpStatus GdipGetFontHeight(GDIPCONST GpFont* font, GDIPCONST GpGraphics* graphics, REAL* height) {
    GObj* fo = as_obj(font);
    (void)graphics;
    if (!fo || !height) return InvalidParameter;
    *height = fo->font_size;
    return Ok;
}
GpStatus GdipGetFontStyle(GDIPCONST GpFont* font, INT* style) {
    GObj* o = as_obj(font);
    if (!o || !style) return InvalidParameter;
    *style = o->font_style;
    return Ok;
}
GpStatus GdipGetFontUnit(GDIPCONST GpFont*, Unit* unit) { if (unit) *unit = UnitPixel; return Ok; }
GpStatus GdipGetFontCollectionFamilyList(GpFontCollection* collection, INT count, GpFontFamily** families, INT* num_found) {
    (void)collection;
    if (!families || !num_found) return InvalidParameter;
    *num_found = std::min(count, 1);
    if (count > 0) {
        GObj* o = new_obj(GObj::Kind::Family);
        o->family = std::make_shared<FamilyData>();
        o->family->name = "sans";
        o->family->shared = openusm::port_gdi::load_ttf_for("sans");
        families[0] = reinterpret_cast<GpFontFamily*>(o);
    }
    return Ok;
}
GpStatus GdipNewPrivateFontCollection(GpFontCollection** collection) {
    if (!collection) return InvalidParameter;
    *collection = reinterpret_cast<GpFontCollection*>(new_obj(GObj::Kind::FontCollection));
    return Ok;
}
GpStatus GdipDeletePrivateFontCollection(GpFontCollection* collection) { delete as_obj(collection); return Ok; }
GpStatus GdipPrivateAddMemoryFont(GpFontCollection* collection, GDIPCONST char* font_data, INT length) {
    (void)collection; (void)font_data; (void)length;
    return Ok;
}
GpStatus GdipPrivateAddFontFile(GpFontCollection*, GDIPCONST WCHAR*) { return Ok; }
GpStatus GdipGetFontCollectionFamilyCount(GDIPCONST GpFontCollection*, INT* num_families) {
    if (!num_families) return InvalidParameter;
    *num_families = 1;
    return Ok;
}

// ---------- string format ----------
GpStatus GdipCreateStringFormat(INT format_flags, LANGID language, GpStringFormat** format) {
    (void)language;
    if (!format) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::StringFormat);
    o->format_flags = format_flags;
    *format = reinterpret_cast<GpStringFormat*>(o);
    return Ok;
}
GpStatus GdipDeleteStringFormat(GpStringFormat* format) { delete as_obj(format); return Ok; }
GpStatus GdipCloneStringFormat(GDIPCONST GpStringFormat* format, GpStringFormat** clone) {
    GObj* src = as_obj(format);
    if (!src || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::StringFormat);
    o->format_flags = src->format_flags;
    *clone = reinterpret_cast<GpStringFormat*>(o);
    return Ok;
}
GpStatus GdipStringFormatGetGenericDefault(GpStringFormat** format) {
    INT flags = 0;
    return GdipCreateStringFormat(flags, 0, format);
}
GpStatus GdipStringFormatGetGenericTypographic(GpStringFormat** format) {
    INT flags = int(StringFormatFlagsLineLimit) | int(StringFormatFlagsNoClip) | int(StringFormatFlagsNoWrap);
    return GdipCreateStringFormat(flags, 0, format);
}
GpStatus GdipSetStringFormatFlags(GpStringFormat* format, INT flags) {
    GObj* o = as_obj(format);
    if (!o) return InvalidParameter;
    o->format_flags = flags;
    return Ok;
}
GpStatus GdipGetStringFormatFlags(GDIPCONST GpStringFormat* format, INT* flags) {
    GObj* o = as_obj(format);
    if (!o || !flags) return InvalidParameter;
    *flags = o->format_flags;
    return Ok;
}
GpStatus GdipSetStringFormatAlign(GpStringFormat*, StringAlignment) { return Ok; }
GpStatus GdipGetStringFormatAlign(GDIPCONST GpStringFormat*, StringAlignment*) { return Ok; }
GpStatus GdipSetStringFormatLineAlign(GpStringFormat*, StringAlignment) { return Ok; }
GpStatus GdipGetStringFormatLineAlign(GDIPCONST GpStringFormat*, StringAlignment*) { return Ok; }
GpStatus GdipSetStringFormatTrimming(GpStringFormat*, StringTrimming) { return Ok; }
GpStatus GdipGetStringFormatTrimming(GDIPCONST GpStringFormat*, StringTrimming*) { return Ok; }
GpStatus GdipSetStringFormatTabStops(GpStringFormat*, REAL, INT, GDIPCONST REAL*) { return Ok; }
GpStatus GdipGetStringFormatTabStopCount(GDIPCONST GpStringFormat*, INT* count) { if (count) *count = 0; return Ok; }
GpStatus GdipGetStringFormatTabStops(GDIPCONST GpStringFormat*, INT, REAL*) { return Ok; }
GpStatus GdipSetStringFormatDigitSubstitution(GpStringFormat*, LANGID, StringDigitSubstitute) { return Ok; }
GpStatus GdipGetStringFormatDigitSubstitution(GDIPCONST GpStringFormat*, LANGID*, StringDigitSubstitute*) { return Ok; }
GpStatus GdipSetStringFormatHotkeyPrefix(GpStringFormat*, HotkeyPrefix) { return Ok; }
GpStatus GdipGetStringFormatHotkeyPrefix(GDIPCONST GpStringFormat*, HotkeyPrefix*) { return Ok; }
GpStatus GdipSetStringFormatMeasurableCharacterRanges(GpStringFormat*, INT, GDIPCONST CharacterRange*) { return Ok; }
GpStatus GdipGetStringFormatMeasurableCharacterRanges(GDIPCONST GpStringFormat*, INT, CharacterRange*) { return Ok; }

// [linux-port] Cached-generic storage (BSS data, see previous fix):
// the C++ wrapper writes lazily-built objects through these pointers.
void* _GdipStringFormatCachedGenericDefault = nullptr;
void* _GdipStringFormatCachedGenericTypographic = nullptr;
void* _GdipFontFamilyCachedGenericMonospace = nullptr;
void* _GdipFontFamilyCachedGenericSansSerif = nullptr;
void* _GdipFontFamilyCachedGenericSerif = nullptr;

}  // extern "C"
// [linux-port] ImageAttributes lifecycle (used by remaster image()).
extern "C" {
GpStatus GdipCreateImageAttributes(GpImageAttributes** attrs) {
    if (!attrs) return InvalidParameter;
    *attrs = reinterpret_cast<GpImageAttributes*>(new_obj(GObj::Kind::ImageAttrs));
    return Ok;
}
GpStatus GdipDisposeImageAttributes(GpImageAttributes* attrs) { delete as_obj(attrs); return Ok; }
GpStatus GdipCloneImageAttributes(GDIPCONST GpImageAttributes* src, GpImageAttributes** clone) {
    GObj* s = as_obj(src);
    if (!s || !clone) return InvalidParameter;
    GObj* o = new_obj(GObj::Kind::ImageAttrs);
    for (int i = 0; i < 25; ++i) o->color_matrix[i] = s->color_matrix[i];
    o->has_color_matrix = s->has_color_matrix; o->wrap_mode = s->wrap_mode;
    *clone = reinterpret_cast<GpImageAttributes*>(o);
    return Ok;
}
}  // extern "C"
// [linux-port] Integer-coordinate wrappers used by the C++ GDI+ classes.
extern "C" {
GpStatus GdipGraphicsClear(GpGraphics* g, ARGB color) { return GdipClear(g, color); }
GpStatus GdipAddPathEllipseI(GpPath* path, INT x, INT y, INT w, INT h) {
    return GdipAddPathEllipse(path, float(x), float(y), float(w), float(h));
}
GpStatus GdipFillRectangleI(GpGraphics* g, GDIPCONST GpBrush* brush, INT x, INT y, INT w, INT h) {
    return GdipFillRectangle(g, brush, float(x), float(y), float(w), float(h));
}
GpStatus GdipDrawRectangleI(GpGraphics* g, GDIPCONST GpPen* pen, INT x, INT y, INT w, INT h) {
    return GdipDrawRectangle(g, pen, float(x), float(y), float(w), float(h));
}
GpStatus GdipFillEllipseI(GpGraphics* g, GDIPCONST GpBrush* brush, INT x, INT y, INT w, INT h) {
    return GdipFillEllipse(g, brush, float(x), float(y), float(w), float(h));
}
GpStatus GdipDrawEllipseI(GpGraphics* g, GDIPCONST GpPen* pen, INT x, INT y, INT w, INT h) {
    return GdipDrawEllipse(g, pen, float(x), float(y), float(w), float(h));
}
GpStatus GdipDrawLineI(GpGraphics* g, GDIPCONST GpPen* pen, INT x1, INT y1, INT x2, INT y2) {
    return GdipDrawLine(g, pen, float(x1), float(y1), float(x2), float(y2));
}
}  // extern "C"
