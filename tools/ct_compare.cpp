// ct_compare FONT [sizes...] -- mayag's production glyphs against CoreText's.
//
// Draws every Basic Latin / Latin-1 glyph the font has with CoreGraphics (the
// default macOS text pipeline: font smoothing on, subpixel positioning and
// quantising on, 8-bit RGB context) and with mayag's FontStack::glyph (the
// path every hand frame takes), on the same pen origin, and prints how far
// apart the pixels are: mean / worst absolute difference (0-255), ink error
// (total coverage, %), and the vertical drift of the ink's centre of mass.
//
//   CT_LOOK=cg|standard|portable   which mayag TextLook (default: standard)
//   CT_BACKEND=bitmap|view         bitmap: a plain CGBitmapContext; view: an NSView at 2x (needs
//                                  -x objective-c++ -framework AppKit; size = DEVICE px, 26 = 13 pt)
//   CT_CS=srgb|device|p3|linear    the CoreGraphics context's colour space
//   CT_INK=white|black             text colour (white: smoothing level 4)
//   CT_LIST=N                      list glyphs whose ink is off by more than N %
//   CT_DUMP=hex                    print one glyph from both, side by side
//   CT_WGHT=N                      pin a variable font's wght axis on both sides (default: 400 for mayag,
//                                  the font's own default instance for CoreText)
//
//   clang++ -std=gnu++2c -O1 -Iinclude -Ithird_party/jaal/include \
//       -framework CoreText -framework CoreGraphics -framework CoreFoundation \
//       tools/ct_compare.cpp -o /tmp/ct_compare
#include <mayag/font/font.hpp>

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// Private CoreGraphics call (Chromium and Skia use it too): the smoothing style a window context carries.
extern "C" void CGContextSetFontSmoothingStyle(CGContextRef, int);

namespace {
constexpr int W = 160, H = 160, PEN_X = 48, BASE_Y = 100;   // pen origin, image rows from the top

struct Img {
    int x0 = 0, y0 = 0, w = 0, h = 0;   // relative to the pen (x right, y down)
    std::vector<std::uint8_t> a;
    [[nodiscard]] int at(int x, int y) const {
        if (x < x0 || y < y0 || x >= x0 + w || y >= y0 + h) return 0;
        return a[static_cast<std::size_t>(y - y0) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x - x0)];
    }
};

CTFontRef make_font(const char* path, double size) {
    CFStringRef p = CFStringCreateWithCString(nullptr, path, kCFStringEncodingUTF8);
    CFURLRef url = CFURLCreateWithFileSystemPath(nullptr, p, kCFURLPOSIXPathStyle, false);
    CFArrayRef descs = CTFontManagerCreateFontDescriptorsFromURL(url);
    CTFontRef f = nullptr;
    if (descs && CFArrayGetCount(descs) > 0) {
        // A variable font file yields one descriptor per named instance, Light first
        // for SF Mono; the comparison wants Regular, which is what mayag's CSS 400 maps to.
        CFIndex pick = 0;
        for (CFIndex i = 0; i < CFArrayGetCount(descs); ++i) {
            CFStringRef ps = static_cast<CFStringRef>(CTFontDescriptorCopyAttribute(
                static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(descs, i)), kCTFontNameAttribute));
            const bool regular = ps && CFStringHasSuffix(ps, CFSTR("-Regular"));
            if (ps) CFRelease(ps);
            if (regular) { pick = i; break; }
        }
        CTFontDescriptorRef d = static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(descs, pick));
        // CT_WGHT pins the variable-font weight axis so both sides draw the same instance
        // (a variable font's default instance is not necessarily wght 400).
        if (const char* w = std::getenv("CT_WGHT")) {
            const int tag = 0x77676874;   // 'wght'
            CFNumberRef axis = CFNumberCreate(nullptr, kCFNumberIntType, &tag);
            const double wv = std::atof(w);
            CFNumberRef val = CFNumberCreate(nullptr, kCFNumberDoubleType, &wv);
            CTFontDescriptorRef d2 = CTFontDescriptorCreateCopyWithVariation(d, axis, static_cast<CGFloat>(wv));
            f = CTFontCreateWithFontDescriptor(d2, size, nullptr);
            CFRelease(d2); CFRelease(axis); CFRelease(val);
        } else {
            f = CTFontCreateWithFontDescriptor(d, size, nullptr);
        }
    }
    if (descs) CFRelease(descs);
    CFRelease(url);
    CFRelease(p);
    return f;
}

// One glyph through CoreGraphics at pen (PEN_X + frac, BASE_Y), as coverage.
Img cg_glyph(CTFontRef font, CGGlyph g, bool white_ink, double frac);
#ifdef __OBJC__
}  // namespace
#import <AppKit/AppKit.h>
@interface CtGlyphView : NSView {
  @public
    CTFontRef ct; CGGlyph glyph; CGPoint pen; bool white;
}
@end
@implementation CtGlyphView
- (void)drawRect:(NSRect)r {
    (void)r;
    CGContextRef c = NSGraphicsContext.currentContext.CGContext;
    const CGFloat bg = white ? 0.0 : 1.0, fg = white ? 1.0 : 0.0;
    CGContextSetRGBFillColor(c, bg, bg, bg, 1);
    CGContextFillRect(c, NSRectToCGRect(self.bounds));
    CGContextSetRGBFillColor(c, fg, fg, fg, 1);
    CTFontDrawGlyphs(ct, &glyph, &pen, 1, c);   // the context AppKit gives a view: nothing set by hand
}
@end
namespace {
// The same glyph the way a native app draws it: an NSView at 2x (Retina), AppKit's own context.
Img view_glyph(CTFontRef font, CGGlyph g, bool white_ink, double frac) {
    @autoreleasepool {
        static bool announced = false;
        if (!announced) { announced = true; std::fprintf(stderr, "[ct_compare] NSView backend, backing scale 2x\n"); }
        const double scale = 2.0;
        CTFontRef half = CTFontCreateCopyWithAttributes(font, CTFontGetSize(font) / scale, nullptr, nullptr);
        CtGlyphView* v = [[CtGlyphView alloc] initWithFrame:NSMakeRect(0, 0, W / scale, H / scale)];
        v->ct = half; v->glyph = g; v->white = white_ink;
        v->pen = CGPointMake((PEN_X + frac) / scale, (H - BASE_Y) / scale);
        NSBitmapImageRep* rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr pixelsWide:W pixelsHigh:H bitsPerSample:8
                                                                  samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSCalibratedRGBColorSpace
                                                                     bytesPerRow:0 bitsPerPixel:32];
        rep.size = NSMakeSize(W / scale, H / scale);   // 2 pixels per point
        [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
        const int gi = (rep.bitmapFormat & NSBitmapFormatAlphaFirst) ? 2 : 1;
        const int bpp = static_cast<int>(rep.bitsPerPixel) / 8, bpr = static_cast<int>(rep.bytesPerRow);
        std::vector<std::uint8_t> cov(static_cast<std::size_t>(W) * H);
        int xmin = W, ymin = H, xmax = -1, ymax = -1;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const int gch = rep.bitmapData[y * bpr + x * bpp + gi];
                const int c = white_ink ? gch : 255 - gch;
                cov[static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(c);
                if (c > 0) { xmin = std::min(xmin, x); xmax = std::max(xmax, x); ymin = std::min(ymin, y); ymax = std::max(ymax, y); }
            }
        CFRelease(half);
        Img r;
        if (xmax < 0) return r;
        r.x0 = xmin - PEN_X; r.y0 = ymin - BASE_Y; r.w = xmax - xmin + 1; r.h = ymax - ymin + 1;
        r.a.resize(static_cast<std::size_t>(r.w) * static_cast<std::size_t>(r.h));
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) r.a[static_cast<std::size_t>(y * r.w + x)] = cov[static_cast<std::size_t>(ymin + y) * W + static_cast<std::size_t>(xmin + x)];
        return r;
    }
}
#endif
Img cg_glyph(CTFontRef font, CGGlyph g, bool white_ink, double frac) {
#ifdef __OBJC__
    if (std::getenv("CT_BACKEND") && std::string{std::getenv("CT_BACKEND")} == "view") return view_glyph(font, g, white_ink, frac);
#endif
    static std::vector<std::uint8_t> buf(static_cast<std::size_t>(W) * H * 4);
    const char* csn = std::getenv("CT_CS") ? std::getenv("CT_CS") : "srgb";
    const std::string cn = csn;
    CGColorSpaceRef cs = cn == "device" ? CGColorSpaceCreateDeviceRGB()
                       : cn == "p3"     ? CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3)
                       : cn == "linear" ? CGColorSpaceCreateWithName(kCGColorSpaceLinearSRGB)
                       : cn == "gray"   ? CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2)
                                        : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(buf.data(), W, H, 8, W * 4, cs,
                                             static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst) | static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little));
    CGColorSpaceRelease(cs);
    const CGFloat bg = white_ink ? 0.0 : 1.0, fg = white_ink ? 1.0 : 0.0;
    CGContextSetRGBFillColor(ctx, bg, bg, bg, 1);
    CGContextFillRect(ctx, CGRectMake(0, 0, W, H));
    CGContextSetRGBFillColor(ctx, fg, fg, fg, 1);
    CGContextSetAllowsAntialiasing(ctx, true);
    CGContextSetShouldAntialias(ctx, true);
    CGContextSetAllowsFontSmoothing(ctx, true);
    CGContextSetShouldSmoothFonts(ctx, true);
    CGContextSetAllowsFontSubpixelPositioning(ctx, true);
    CGContextSetShouldSubpixelPositionFonts(ctx, true);
    CGContextSetAllowsFontSubpixelQuantization(ctx, true);
    CGContextSetShouldSubpixelQuantizeFonts(ctx, true);
    if (const char* st = std::getenv("CT_STYLE")) CGContextSetFontSmoothingStyle(ctx, std::atoi(st));
    const CGPoint pos = CGPointMake(PEN_X + frac, H - BASE_Y);
    CTFontDrawGlyphs(font, &g, &pos, 1, ctx);
    CGContextRelease(ctx);

    int xmin = W, ymin = H, xmax = -1, ymax = -1;
    std::vector<std::uint8_t> cov(static_cast<std::size_t>(W) * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const int gch = buf[(static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4 + 1];   // green (BGRA)
            const int c = white_ink ? gch : 255 - gch;
            cov[static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)] = static_cast<std::uint8_t>(c);
            if (c > 0) { xmin = std::min(xmin, x); xmax = std::max(xmax, x); ymin = std::min(ymin, y); ymax = std::max(ymax, y); }
        }
    Img r;
    if (xmax < 0) return r;
    r.x0 = xmin - PEN_X; r.y0 = ymin - BASE_Y; r.w = xmax - xmin + 1; r.h = ymax - ymin + 1;
    r.a.resize(static_cast<std::size_t>(r.w) * static_cast<std::size_t>(r.h));
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x) r.a[static_cast<std::size_t>(y * r.w + x)] = cov[static_cast<std::size_t>(ymin + y) * W + static_cast<std::size_t>(xmin + x)];
    return r;
}

Img my_glyph(mayag::typo::FontStack& st, std::uint16_t gid, float size, int phase, int smoothing) {
    static const float wght = std::getenv("CT_WGHT") ? static_cast<float>(std::atof(std::getenv("CT_WGHT"))) : 400.0f;
    const auto* g = st.glyph(0, gid, size, wght, {}, false, phase, smoothing);
    Img r;
    if (!g || !g->valid || g->size.x <= 0) return r;
    const auto& at = st.atlas();
    r.w = static_cast<int>(g->size.x); r.h = static_cast<int>(g->size.y);
    r.x0 = static_cast<int>(std::lround(g->bearing.x)); r.y0 = static_cast<int>(std::lround(g->bearing.y));
    r.a.resize(static_cast<std::size_t>(r.w) * static_cast<std::size_t>(r.h));
    for (int y = 0; y < r.h; ++y)
        for (int x = 0; x < r.w; ++x)
            r.a[static_cast<std::size_t>(y * r.w + x)] =
                at.pixels()[static_cast<std::size_t>(static_cast<int>(g->atlas_rect.top()) + y) * static_cast<std::size_t>(at.width()) +
                            static_cast<std::size_t>(static_cast<int>(g->atlas_rect.left()) + x)];
    return r;
}

double centroid_y(const Img& i, double& ink) {
    double s = 0; ink = 0;
    for (int y = 0; y < i.h; ++y)
        for (int x = 0; x < i.w; ++x) { const double v = i.a[static_cast<std::size_t>(y * i.w + x)]; ink += v; s += v * (i.y0 + y + 0.5); }
    return ink > 0 ? s / ink : 0;
}
double centroid_x(const Img& i) {
    double s = 0, ink = 0;
    for (int y = 0; y < i.h; ++y)
        for (int x = 0; x < i.w; ++x) { const double v = i.a[static_cast<std::size_t>(y * i.w + x)]; ink += v; s += v * (i.x0 + x + 0.5); }
    return ink > 0 ? s / ink : 0;
}
}  // namespace

int main(int argc, char** argv) {
    using namespace mayag::typo;
    if (argc < 2) { std::fprintf(stderr, "usage: ct_compare FONT [size...]\n"); return 2; }
    std::vector<float> sizes;
    for (int i = 2; i < argc; ++i) sizes.push_back(static_cast<float>(std::atof(argv[i])));
    if (sizes.empty()) sizes = {12, 13, 14, 15, 16, 18, 26, 28};

    const char* look_s = std::getenv("CT_LOOK") ? std::getenv("CT_LOOK") : "standard";
    const std::string look = look_s;
    const bool white = !std::getenv("CT_INK") || std::string{std::getenv("CT_INK")} != "black";
    const double list_over = std::getenv("CT_LIST") ? std::atof(std::getenv("CT_LIST")) : -1.0;

    auto face = Face::from_file(argv[1], 0);
    if (!face) { std::fprintf(stderr, "mayag cannot open %s\n", argv[1]); return 1; }
    FontConfig cfg = look == "cg" ? FontConfig::coregraphics() : look == "portable" ? FontConfig::portable() : FontConfig::standard();
    cfg.mode = RenderMode::bitmap;
    FontStack stack{cfg};
    stack.add(face);

    std::vector<char32_t> cps;
    for (char32_t c = 0x21; c < 0x7f; ++c) cps.push_back(c);
    for (char32_t c = 0xa1; c < 0x100; ++c) cps.push_back(c);

    std::printf("look=%s ink=%s font=%s\n", look.c_str(), white ? "white" : "black", argv[1]);
    std::printf("%-6s %6s %8s %7s %7s %9s %9s %9s %9s\n", "px", "glyphs", "meanΔ", "worstΔ", "px>32", "ink err%", "ink bias%", "dy px", "dx px");
    for (const float size : sizes) {
        CTFontRef ct = make_font(argv[1], static_cast<double>(size));
        if (!ct) { std::fprintf(stderr, "CoreText cannot open %s\n", argv[1]); return 1; }
        double sum = 0, ink_err = 0, ink_bias = 0, dy_sum = 0, dx_sum = 0;
        long px = 0, big = 0;
        int n = 0, worst = 0;
        char32_t worst_cp = 0;
        std::vector<std::pair<double, char32_t>> bad;
        for (const char32_t cp : cps) {
            const std::uint16_t gid = face->glyph_for(cp);
            if (gid == 0) continue;
            UniChar u = static_cast<UniChar>(cp);
            CGGlyph cg = 0;
            if (!CTFontGetGlyphsForCharacters(ct, &u, &cg, 1) || cg == 0) continue;
            const Img a = cg_glyph(ct, cg, white, 0.0);
            const Img b = my_glyph(stack, gid, size, 0, white ? 4 : 0);
            if (a.w == 0 && b.w == 0) continue;
            const int x0 = std::min(a.x0, b.x0), y0 = std::min(a.y0, b.y0);
            const int x1 = std::max(a.x0 + a.w, b.x0 + b.w), y1 = std::max(a.y0 + a.h, b.y0 + b.h);
            int gworst = 0;
            double ia = 0, ib = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const int va = a.at(x, y), vb = b.at(x, y), d = std::abs(va - vb);
                    ia += va; ib += vb; sum += d; ++px; gworst = std::max(gworst, d);
                    if (d > 32) ++big;
                }
            if (const char* dmp = std::getenv("CT_DUMP"); dmp && static_cast<char32_t>(std::strtoul(dmp, nullptr, 16)) == cp) {
                std::printf("U+%04X %g px  coretext (%d,%d %dx%d)  mayag (%d,%d %dx%d)   [ct/mayag]\n", static_cast<unsigned>(cp), static_cast<double>(size),
                            a.x0, a.y0, a.w, a.h, b.x0, b.y0, b.w, b.h);
                for (int y = y0; y < y1; ++y) {
                    for (int x = x0; x < x1; ++x) std::printf(" %3d/%-3d", a.at(x, y), b.at(x, y));
                    std::printf("\n");
                }
            }
            ++n;
            if (ia > 0) {
                const double e = (ib - ia) / ia * 100.0;
                ink_err += std::fabs(e); ink_bias += e;
                if (list_over >= 0 && std::fabs(e) > list_over) bad.emplace_back(e, cp);
                double t1 = 0, t2 = 0;
                dy_sum += centroid_y(b, t1) - centroid_y(a, t2);
                dx_sum += centroid_x(b) - centroid_x(a);
            }
            if (gworst > worst) { worst = gworst; worst_cp = cp; }
        }
        std::printf("%-6g %6d %8.3f %7d %7ld %9.2f %+9.2f %+9.3f %+9.3f   (worst pixel U+%04X)\n", static_cast<double>(size), n,
                    px ? sum / static_cast<double>(px) : 0.0, worst, big, n ? ink_err / n : 0.0, n ? ink_bias / n : 0.0,
                    n ? dy_sum / n : 0.0, n ? dx_sum / n : 0.0, static_cast<unsigned>(worst_cp));
        for (const auto& [e, cp] : bad) std::printf("   U+%04X (%c) ink %+.1f%%\n", static_cast<unsigned>(cp), cp < 0x7f ? static_cast<char>(cp) : '?', e);
        CFRelease(ct);
    }
    return 0;
}
