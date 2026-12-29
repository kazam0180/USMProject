// [linux-port] See gdi_raster.h.
#define STB_TRUETYPE_IMPLEMENTATION
#include "third_party/stb_truetype.h"

#include "gdi_raster.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace openusm::port_gdi {
namespace {

std::shared_ptr<FontShared> load_ttf_file(const std::string& path);
std::shared_ptr<FontShared> load_ttf_for_family_impl(const std::string& lower_name);

struct FontCache {
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<FontShared>> by_family;
    std::unordered_map<std::string, std::shared_ptr<FontShared>> by_path;
};
FontCache& cache() { static FontCache c; return c; }

std::string lower_str(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}
std::string narrow(const wchar_t* text) {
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
std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const auto size = in.tellg();
    if (size <= 0) return {};
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(data.data()), size)) return {};
    return data;
}
bool is_cff(const std::vector<std::uint8_t>& data) {
    return data.size() >= 4 && !std::memcmp(data.data(), "OTTO", 4);
}
bool is_ttf(const std::vector<std::uint8_t>& data) {
    if (data.size() < 12) return false;
    const std::uint32_t tag = (std::uint32_t{data[0]} << 24) | (std::uint32_t{data[1]} << 16) |
                              (std::uint32_t{data[2]} << 8) | data[3];
    return tag == 0x00010000 || tag == 0x74727565 /*true*/ || tag == 0x74746331 /*ttcf*/;
}
std::shared_ptr<FontShared> make_shared_from_bytes(std::vector<std::uint8_t> bytes) {
    if (bytes.empty()) return nullptr;
    const bool cff = is_cff(bytes);
    if (!cff && !is_ttf(bytes)) return nullptr;
    auto shared = std::make_shared<FontShared>();
    shared->is_cff = cff;
    shared->ttf = std::move(bytes);
    if (!cff) {
        auto* info = new stbtt_fontinfo{};
        if (!stbtt_InitFont(info, shared->ttf.data(), 0)) { delete info; return nullptr; }
        shared->info = info;
        // stb_truetype has no public unitsPerEm field; read head.unitsPerEm
        // (offset 18, uint16 BE) directly from the TTF bytes.
        shared->units_per_em = shared->ttf.size() >= 20
            ? float((unsigned(shared->ttf[18]) << 8) | shared->ttf[19]) : 1000.f;
        int ascent = 0, descent = 0, line_gap = 0;
        stbtt_GetFontVMetrics(info, &ascent, &descent, &line_gap);
        const float scale = shared->units_per_em > 0 ? 1.f / shared->units_per_em : 0.f;
        shared->ascent = ascent * scale;
        shared->descent = descent * scale;
        shared->line_gap = line_gap * scale;
    }
    return shared;
}
std::shared_ptr<FontShared> load_ttf_file(const std::string& path) {
    auto& c = cache();
    std::lock_guard<std::mutex> lock(c.mutex);
    auto it = c.by_path.find(path);
    if (it != c.by_path.end()) return it->second;
    auto shared = make_shared_from_bytes(read_file(path));
    c.by_path[path] = shared;
    return shared;
}
// Family lookup: substring match on fontconfig-ish filenames is fragile;
// instead index a small known-good set plus DejaVu fallbacks.
std::shared_ptr<FontShared> load_ttf_for_family_impl(const std::string& lower_name) {
    auto& c = cache();
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        auto it = c.by_family.find(lower_name);
        if (it != c.by_family.end()) return it->second;
    }
    struct Candidate { const char* path; const char* match; bool bold; };
    static const Candidate candidates[] = {
        {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "dejavu sans", true},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "dejavu sans", false},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf", "dejavu sans mono", true},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "dejavu sans mono", false},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf", "dejavu serif", true},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf", "dejavu serif", false},
    };
    std::shared_ptr<FontShared> found;
    if (!lower_name.empty()) {
        for (const auto& cand : candidates) {
            if (lower_name.find(cand.match) != std::string::npos ||
                std::string(cand.match).find(lower_name) != std::string::npos) {
                found = load_ttf_file(cand.path);
                if (found) break;
            }
        }
    }
    if (!found) found = load_ttf_file("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
    std::lock_guard<std::mutex> lock(c.mutex);
    c.by_family[lower_name] = found;
    return found;
}
const FontShared* shared_of(const FamilyData* fam) {
    return fam && fam->shared ? fam->shared.get() : nullptr;
}
Gdiplus::PointF xform(const Gdiplus::PointF& p, const Gdiplus::Matrix* m) {
    if (!m) return p;
    Gdiplus::REAL e[6];
    m->GetElements(e);
    return {p.X * e[0] + p.Y * e[2] + e[4], p.X * e[1] + p.Y * e[3] + e[5]};
}
std::uint32_t premul_argb(std::uint32_t argb, float scale) {
    const auto conv = [&](unsigned v) { return unsigned(std::lround(float(v) * scale)); };
    return (conv(argb >> 24) << 24) | (conv((argb >> 16) & 0xFF) << 16) |
           (conv((argb >> 8) & 0xFF) << 8) | conv(argb & 0xFF);
}
void blend_bgra(std::uint8_t* dst, int stride, int x, int y, std::uint32_t src_premul_argb) {
    // Source is premultiplied ARGB; destination buffer is BGRA bytes of
    // premultiplied ARGB (the painter's convention), so blend in ARGB
    // space then store back in the same byte order.
    std::uint8_t* px = dst + std::size_t(y) * std::size_t(stride) + std::size_t(x) * 4;
    std::uint32_t cur = 0;
    std::memcpy(&cur, px, 4);
    const unsigned sa = (src_premul_argb >> 24) & 0xFF;
    if (!sa) return;
    const unsigned inv = 255 - sa;
    const unsigned na = sa + (((cur >> 24) & 0xFF) * inv + 127) / 255;
    const unsigned nr = ((src_premul_argb >> 16) & 0xFF) + (((cur >> 16) & 0xFF) * inv + 127) / 255;
    const unsigned ng = ((src_premul_argb >> 8) & 0xFF) + (((cur >> 8) & 0xFF) * inv + 127) / 255;
    const unsigned nb = (src_premul_argb & 0xFF) + ((cur & 0xFF) * inv + 127) / 255;
    const std::uint32_t out = (std::min(na, 255u) << 24) | (std::min(nr, 255u) << 16) |
                              (std::min(ng, 255u) << 8) | std::min(nb, 255u);
    std::memcpy(px, &out, 4);
}
bool in_clip(const Gdiplus::RectF* clip, float x, float y) {
    return !clip || (x >= clip->X && y >= clip->Y && x < clip->X + clip->Width && y < clip->Y + clip->Height);
}

}  // namespace

std::shared_ptr<FontShared> load_ttf_for(const std::string& family_name) {
    return load_ttf_for_family_impl(lower_str(family_name));
}

FontShared::~FontShared() {
    if (info) { delete static_cast<stbtt_fontinfo*>(info); info = nullptr; }
}

std::vector<Gdiplus::PointF> flatten(const PathData& path, const Gdiplus::Matrix* m) {
    std::vector<Gdiplus::PointF> out;
    Gdiplus::PointF cur{0, 0};
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (const Seg& s : path.segs) {
        if (s.type == 0) {
            cur = s.a;
            if (!out.empty()) out.push_back({nan, 0});
            out.push_back(xform(cur, m));
        } else if (s.type == 1) {
            cur = s.a;
            out.push_back(xform(cur, m));
        } else {
            const int steps = 16;
            for (int i = 1; i <= steps; ++i) {
                const float t = float(i) / steps, u = 1.f - t;
                Gdiplus::PointF p{
                    u * u * u * cur.X + 3 * u * u * t * s.a.X + 3 * u * t * t * s.b.X + t * t * t * s.c.X,
                    u * u * u * cur.Y + 3 * u * u * t * s.a.Y + 3 * u * t * t * s.b.Y + t * t * t * s.c.Y};
                out.push_back(xform(p, m));
            }
            cur = s.c;
        }
    }
    return out;
}

void fill_path(std::uint8_t* dst, int w, int h, int stride,
               const std::vector<Gdiplus::PointF>& poly, bool winding,
               Gdiplus::GpBrush* brush, const Gdiplus::RectF* clip) {
    if (!dst || w <= 0 || h <= 0 || poly.empty() || !brush) return;
    std::vector<std::vector<Gdiplus::PointF>> subs;
    std::vector<Gdiplus::PointF> cur;
    for (const auto& p : poly) {
        if (std::isnan(p.X)) { if (!cur.empty()) subs.push_back(std::move(cur)); cur.clear(); }
        else cur.push_back(p);
    }
    if (!cur.empty()) subs.push_back(std::move(cur));
    if (subs.empty()) return;
    float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
    for (auto& s : subs) for (auto& p : s) {
        minx = std::min(minx, p.X); maxx = std::max(maxx, p.X);
        miny = std::min(miny, p.Y); maxy = std::max(maxy, p.Y);
    }
    const int x0 = std::max(0, int(std::floor(minx))), x1 = std::min(w - 1, int(std::ceil(maxx)));
    const int y0 = std::max(0, int(std::floor(miny))), y1 = std::min(h - 1, int(std::ceil(maxy)));
    if (x1 < x0 || y1 < y0) return;
    for (int y = y0; y <= y1; ++y) {
        const float py = y + 0.5f;
        for (int x = x0; x <= x1; ++x) {
            const float px = x + 0.5f;
            if (!in_clip(clip, px, py)) continue;
            long cross = 0;
            for (auto& s : subs) {
                if (s.size() < 2) continue;
                for (std::size_t i = 0; i < s.size(); ++i) {
                    const auto& a = s[i];
                    const auto& b = s[(i + 1) % s.size()];
                    if ((a.Y <= py && b.Y > py) || (b.Y <= py && a.Y > py)) {
                        const float xi = a.X + (py - a.Y) / (b.Y - a.Y) * (b.X - a.X);
                        if (px < xi) ++cross;
                    }
                }
            }
            const bool inside = winding ? (cross != 0) : (cross % 2 != 0);
            if (!inside) continue;
            const auto ev = sample_brush(brush, px, py);
            blend_bgra(dst, stride, x, y, ev.premul_argb);
        }
    }
}

void stroke_path(std::uint8_t* dst, int w, int h, int stride,
                 const std::vector<Gdiplus::PointF>& poly, float width,
                 std::uint32_t argb, bool round_caps, const Gdiplus::RectF* clip) {
    if (!dst || width <= 0 || poly.empty()) return;
    const float r = width * 0.5f;
    const std::uint32_t src = premul_argb(argb, 1.f);
    if ((src >> 24) == 0) return;
    auto seg = [&](const Gdiplus::PointF& a, const Gdiplus::PointF& b) {
        const int x0 = std::max(0, int(std::floor(std::min(a.X, b.X) - r)));
        const int x1 = std::min(w - 1, int(std::ceil(std::max(a.X, b.X) + r)));
        const int y0 = std::max(0, int(std::floor(std::min(a.Y, b.Y) - r)));
        const int y1 = std::min(h - 1, int(std::ceil(std::max(a.Y, b.Y) + r)));
        const float dx = b.X - a.X, dy = b.Y - a.Y;
        const float len2 = dx * dx + dy * dy;
        for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
            const float px = x + 0.5f, py = y + 0.5f;
            if (!in_clip(clip, px, py)) continue;
            const float qx = px - a.X, qy = py - a.Y;
            float t = len2 > 0 ? (qx * dx + qy * dy) / len2 : 0.f;
            float dist2;
            if (t < 0.f) dist2 = qx * qx + qy * qy;
            else if (t > 1.f) { const float ex = px - b.X, ey = py - b.Y; dist2 = ex * ex + ey * ey; }
            else { const float rx = qx - t * dx, ry = qy - t * dy; dist2 = rx * rx + ry * ry; }
            if (dist2 <= r * r) blend_bgra(dst, stride, x, y, src);
        }
        (void)round_caps;
    };
    for (std::size_t i = 1; i < poly.size(); ++i) {
        if (std::isnan(poly[i].X) || std::isnan(poly[i - 1].X)) continue;
        seg(poly[i - 1], poly[i]);
    }
}

float text_width(const FontObjData& font, const wchar_t* text, int length) {
    if (length < 0 && text) length = int(std::wcslen(text)); // GDI+ convention: -1 = NUL-terminated
    if (!text || length <= 0 || !font.family) return 0;
    const FontShared* sh = shared_of(font.family.get());
    if (!sh || !sh->info || sh->is_cff) return 0;
    auto* info = static_cast<stbtt_fontinfo*>(sh->info);
    if (font.size <= 0) return 0;
    const float scale = stbtt_ScaleForPixelHeight(info, font.size);
    float width = 0;
    for (int i = 0; i < length; ++i) {
        const int cp = int(text[i]);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(info, cp, &adv, &lsb);
        width += adv * scale;
        if (i + 1 < length) {
            const int kern = stbtt_GetCodepointKernAdvance(info, cp, int(text[i + 1]));
            width += kern * scale;
        }
    }
    return width;
}
float text_ascent(const FontObjData& font) {
    if (!font.family) return font.size;
    const FontShared* sh = shared_of(font.family.get());
    if (!sh || sh->is_cff) return font.size;
    return font.size * sh->ascent;
}
void draw_text(std::uint8_t* dst, int w, int h, int stride,
               const FontObjData& font, const wchar_t* text, int length,
               const Gdiplus::PointF& origin, std::uint32_t argb,
               const Gdiplus::RectF* clip) {
    if (length < 0 && text) length = int(std::wcslen(text)); // [linux-port] GDI+ -1 convention
    if (!text || length <= 0 || !font.family) return;
    const FontShared* sh = shared_of(font.family.get());
    if (!sh || !sh->info || sh->is_cff) return;
    auto* info = static_cast<stbtt_fontinfo*>(sh->info);
    const float scale = stbtt_ScaleForPixelHeight(info, font.size);
    const std::uint32_t src = premul_argb(argb, 1.f);
    if ((src >> 24) == 0) return;
    float pen_x = origin.X;
    const float baseline = origin.Y + text_ascent(font);
    for (int i = 0; i < length; ++i) {
        const int cp = int(text[i]);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(info, cp, &adv, &lsb);
        int gx = 0, gy = 0, gw = 0, gh = 0;
        std::uint8_t* alpha = stbtt_GetCodepointBitmap(info, scale, scale, cp, &gw, &gh, &gx, &gy);
        if (alpha && gw > 0 && gh > 0) {
            const int ox = int(std::floor(pen_x)) + gx;
            const int oy = int(std::floor(baseline)) + gy;
            for (int y = 0; y < gh; ++y) {
                const int dy = oy + y;
                if (dy < 0 || dy >= h) continue;
                for (int x = 0; x < gw; ++x) {
                    const int dx = ox + x;
                    if (dx < 0 || dx >= w) continue;
                    const float cov = alpha[std::size_t(y) * std::size_t(gw) + std::size_t(x)] / 255.f;
                    if (cov <= 0.f) continue;
                    if (!in_clip(clip, dx + 0.5f, dy + 0.5f)) continue;
                    blend_bgra(dst, stride, dx, dy, premul_argb(src, cov));
                }
            }
            stbtt_FreeBitmap(alpha, nullptr);
        }
        pen_x += adv * scale;
        if (i + 1 < length) pen_x += stbtt_GetCodepointKernAdvance(info, cp, int(text[i + 1])) * scale;
    }
}
std::vector<Gdiplus::PointF> glyph_outline(const FamilyData& family, std::uint32_t codepoint) {
    std::vector<Gdiplus::PointF> out;
    const FontShared* sh = shared_of(&family);
    if (!sh || !sh->info || sh->is_cff) return out;
    auto* info = static_cast<stbtt_fontinfo*>(sh->info);
    stbtt_vertex* verts = nullptr;
    const int count = stbtt_GetCodepointShape(info, int(codepoint), &verts);
    if (count <= 0 || !verts) return out;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    Gdiplus::PointF cur{0, 0};
    for (int i = 0; i < count; ++i) {
        const stbtt_vertex& v = verts[i];
        const Gdiplus::PointF p{float(v.x), float(v.y)};
        if (v.type == STBTT_vmove) {
            if (!out.empty()) out.push_back({nan, 0});
            cur = p;
            out.push_back(cur);
        } else if (v.type == STBTT_vline) {
            cur = p;
            out.push_back(cur);
        } else if (v.type == STBTT_vcurve) {
            const Gdiplus::PointF ctrl{float(v.cx), float(v.cy)};
            const int steps = 8;
            for (int s = 1; s <= steps; ++s) {
                const float t = float(s) / steps, u = 1.f - t;
                out.push_back({u * u * cur.X + 2 * u * t * ctrl.X + t * t * p.X,
                               u * u * cur.Y + 2 * u * t * ctrl.Y + t * t * p.Y});
            }
            cur = p;
        } else if (v.type == STBTT_vcubic) {
            // stb emits quad curves only in practice; treat end as line.
            cur = p;
            out.push_back(cur);
        }
    }
    stbtt_FreeShape(info, verts);
    return out;
}

}  // namespace openusm::port_gdi
