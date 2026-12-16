// svg_compare FILE.svg... -- mayag's SVG renderer against macOS' own (CoreSVG, via NSImage).
//
// Each file is drawn by both at the same pixel size (longest side SVG_PX, default 64), composited over
// white, and compared per pixel. Reports mean and worst difference (0..255) and the share of pixels
// that differ by more than 32, per file and in total. SVG_DUMP=1 writes /tmp/svgcmp_<name>_{ct,my}.ppm,
// SVG_MAP=1 prints where they differ, SVG_AT=x,y;x,y prints both colours at those pixels.
//
// CoreSVG is a reference for geometry and edge coverage, not for everything: it interpolates gradients
// in its own way (up to ~20 levels off the SVG spec mid-gradient), ignores clip-rule and a clip-path
// on a transformed element, and its edge coverage is the less exact of the two (check against an
// analytic shape before 'fixing' mayag towards it).
//
//   clang++ -std=gnu++2c -O1 -Iinclude -Ithird_party/jaal/include -framework AppKit -framework CoreGraphics \
//       -framework CoreFoundation tools/svg_compare.mm -o /tmp/svg_compare
#include <mayag/image/svg.hpp>
#include <mayag/image/svg_text.hpp>

#import <AppKit/AppKit.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> apple_render(NSImage* img, int W, int H) {
    // A real sRGB bitmap context: NSBitmapImageRep's 'calibrated RGB' would colour-convert the output.
    std::vector<std::uint8_t> out(static_cast<std::size_t>(W) * static_cast<std::size_t>(H) * 4, 0);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(out.data(), static_cast<size_t>(W), static_cast<size_t>(H), 8, static_cast<size_t>(W) * 4, cs,
                                            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast));
    NSGraphicsContext* gc = [NSGraphicsContext graphicsContextWithCGContext:cg flipped:NO];
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:gc];
    gc.imageInterpolation = NSImageInterpolationHigh;
    [img drawInRect:NSMakeRect(0, 0, W, H) fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
    [NSGraphicsContext restoreGraphicsState];
    CGContextRelease(cg);
    CGColorSpaceRelease(cs);
    return out;   // premultiplied RGBA, top row first
}

// over white; `premul` says whether the input colour is already multiplied by alpha
void over_white(const std::uint8_t* p, bool premul, int out[3]) {
    const int a = p[3];
    for (int c = 0; c < 3; ++c) {
        const int v = premul ? p[c] : p[c] * a / 255;
        out[c] = std::clamp(v + (255 - a), 0, 255);
    }
}
}  // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        mayag::imageio::use_system_svg_fonts();
        const int target = std::getenv("SVG_PX") ? std::atoi(std::getenv("SVG_PX")) : 64;
        const bool dump = std::getenv("SVG_DUMP") != nullptr;
        double all_sum = 0; long all_px = 0, all_big = 0; int files = 0, skipped = 0;
        std::printf("%-44s %9s %7s %8s\n", "file", "meanΔ", "worstΔ", "px>32 %");
        for (int i = 1; i < argc; ++i) {
            NSImage* img = [[NSImage alloc] initWithContentsOfFile:[NSString stringWithUTF8String:argv[i]]];
            if (!img || img.size.width <= 0 || img.size.height <= 0) { ++skipped; continue; }
            std::ifstream in(argv[i], std::ios::binary);
            const std::string text{std::istreambuf_iterator<char>(in), {}};
            const double k = static_cast<double>(target) / std::max(img.size.width, img.size.height);
            const int W = std::max(1, static_cast<int>(std::lround(img.size.width * k)));
            const int H = std::max(1, static_cast<int>(std::lround(img.size.height * k)));
            const auto mine = mayag::imageio::render_svg(text, W, H);
            if (!mine.ok() || mine.width != W || mine.height != H) { ++skipped; std::printf("%-44s mayag failed\n", argv[i]); continue; }
            const auto ref = apple_render(img, W, H);
            double sum = 0; long big = 0; int worst = 0;
            for (int p = 0; p < W * H; ++p) {
                int a[3], b[3];
                over_white(&ref[static_cast<std::size_t>(p) * 4], true, a);
                over_white(&mine.rgba[static_cast<std::size_t>(p) * 4], false, b);
                int d = 0;
                for (int c = 0; c < 3; ++c) d = std::max(d, std::abs(a[c] - b[c]));
                sum += d; worst = std::max(worst, d); if (d > 32) ++big;
            }
            const double n = static_cast<double>(W) * H;
            std::string name = argv[i];
            if (const auto s = name.rfind('/'); s != std::string::npos) name = name.substr(s + 1);
            std::printf("%-44s %9.3f %7d %8.2f\n", name.c_str(), sum / n, worst, 100.0 * static_cast<double>(big) / n);
            all_sum += sum; all_px += W * H; all_big += big; ++files;
            if (const char* at = std::getenv("SVG_AT")) {   // SVG_AT=x,y;x,y  prints both renderings there
                int px = 0, py = 0, used = 0;
                const char* q = at;
                while (std::sscanf(q, "%d,%d%n", &px, &py, &used) == 2) {
                    int a[3], b[3];
                    px = std::clamp(px, 0, W - 1); py = std::clamp(py, 0, H - 1);
                    over_white(&ref[static_cast<std::size_t>(py * W + px) * 4], true, a);
                    over_white(&mine.rgba[static_cast<std::size_t>(py * W + px) * 4], false, b);
                    std::printf("  (%d,%d) coresvg %3d %3d %3d   mayag %3d %3d %3d\n", px, py, a[0], a[1], a[2], b[0], b[1], b[2]);
                    q += used;
                    while (*q == ';' || *q == ' ') ++q;
                }
            }
            if (std::getenv("SVG_MAP")) {   // d>32 '#', >8 '+', >2 '.', else ' '
                for (int y = 0; y < H; ++y) {
                    for (int x = 0; x < W; ++x) {
                        int a[3], b[3], d = 0;
                        over_white(&ref[static_cast<std::size_t>(y * W + x) * 4], true, a);
                        over_white(&mine.rgba[static_cast<std::size_t>(y * W + x) * 4], false, b);
                        for (int c = 0; c < 3; ++c) d = std::max(d, std::abs(a[c] - b[c]));
                        std::putchar(d > 32 ? '#' : d > 8 ? '+' : d > 2 ? '.' : ' ');
                    }
                    std::putchar('\n');
                }
            }
            if (dump) {
                for (int pass = 0; pass < 2; ++pass) {
                    std::string path = "/tmp/svgcmp_" + name + (pass ? "_my.ppm" : "_ct.ppm");
                    std::ofstream o(path, std::ios::binary);
                    o << "P6\n" << W << " " << H << "\n255\n";
                    for (int p = 0; p < W * H; ++p) {
                        int c[3];
                        if (pass) over_white(&mine.rgba[static_cast<std::size_t>(p) * 4], false, c);
                        else over_white(&ref[static_cast<std::size_t>(p) * 4], true, c);
                        for (int q = 0; q < 3; ++q) o.put(static_cast<char>(c[q]));
                    }
                }
            }
        }
        std::printf("\n%d files (%d skipped): mean Δ %.3f, px>32 %.3f%%\n", files, skipped,
                    all_px ? all_sum / static_cast<double>(all_px) : 0.0, all_px ? 100.0 * static_cast<double>(all_big) / static_cast<double>(all_px) : 0.0);
    }
    return 0;
}
