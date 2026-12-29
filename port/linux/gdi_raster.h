#pragma once
// [linux-port] Software rasterizer backing the GDI+ layer: fills/strokes
// flattened paths into a premultiplied-ARGB-equivalent BGRA buffer and
// rasterizes TTF glyphs. Only the surface the remaster painter and the
// mod-font baking use is implemented; unsupported calls are no-ops
// returning Ok (see gdi_stub.cpp). Coordinates: y-down, origin top-left.
#include <windows.h> // [linux-port] PROPID etc. needed before GDI+ headers
#include <gdiplus.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace openusm::port_gdi {

struct Seg {
    int type = 0;  // 0 move, 1 line, 2 cubic
    Gdiplus::PointF a{}, b{}, c{};
};
struct PathData {
    std::vector<Seg> segs;
    bool winding = true;
};
struct FontShared {
    std::vector<std::uint8_t> ttf;
    void* info = nullptr;  // stbtt_fontinfo*, TRUETYPE only
    bool is_cff = false;
    float ascent = 0, descent = 0, line_gap = 0, units_per_em = 0;
    ~FontShared();
};
struct FamilyData {
    std::string name;  // lowercased requested family
    std::shared_ptr<FontShared> shared;  // null = no TTF found
};
struct FontObjData {
    std::shared_ptr<FamilyData> family;
    int style = 0;
    float size = 12.f;
    unsigned height = 0;
};
// Sampled brush colour at a device point. Alpha in premultiplied form
// (colour channels already multiplied by alpha), as GDI+ expects.
struct BrushEval {
    std::uint32_t premul_argb = 0;
};
BrushEval sample_brush(Gdiplus::GpBrush* brush, float x, float y);
std::shared_ptr<FontShared> load_ttf_for(const std::string& family_name);

// Flatten a path to device polylines (path coords x matrix), NaN-separated
// subpaths. Cubic segments subdivided x16.
std::vector<Gdiplus::PointF> flatten(const PathData& path, const Gdiplus::Matrix* m);
void fill_path(std::uint8_t* dst, int w, int h, int stride,
               const std::vector<Gdiplus::PointF>& poly, bool winding,
               Gdiplus::GpBrush* brush, const Gdiplus::RectF* clip);
void stroke_path(std::uint8_t* dst, int w, int h, int stride,
                 const std::vector<Gdiplus::PointF>& poly, float width,
                 std::uint32_t argb, bool round_caps, const Gdiplus::RectF* clip);

// Text metrics at pixel size. Returns advance width (0 if no TTF).
float text_width(const FontObjData& font, const wchar_t* text, int length);
float text_ascent(const FontObjData& font);  // pixel ascent
void draw_text(std::uint8_t* dst, int w, int h, int stride,
               const FontObjData& font, const wchar_t* text, int length,
               const Gdiplus::PointF& origin, std::uint32_t argb,
               const Gdiplus::RectF* clip);
// Glyph outline (flattened, NaN-separated) in glyph-local pixel coords
// at size 1 em, y-up (TrueType convention). Empty if no TTF.
std::vector<Gdiplus::PointF> glyph_outline(const FamilyData& family, std::uint32_t codepoint);

}  // namespace openusm::port_gdi
