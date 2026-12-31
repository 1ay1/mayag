#pragma once
// mayag::backend::Metal — the GPU path
//
// Why this exists, in numbers. The software rasteriser, measured on an M1
// with 200 instances (a modest UI):
//
//     800x600      1.20 ms    832 fps
//     1440x900     2.93 ms    342 fps
//     1600x1200    3.87 ms    258 fps
//     2880x1800    9.22 ms    108 fps
//     3840x2160   13.61 ms     73 fps   <- 82% of a 60 Hz budget
//
// ...and that is BEFORE the CGImage blit, which is another ~45% of present
// because it copies the whole surface on the CPU. A 5K display is already
// past the budget for a UI that does almost nothing. The cost is per-PIXEL
// and no amount of CPU tuning changes that — a GPU does the same work in
// microseconds because it has thousands of lanes instead of eight.
//
// The design is the one the whole framework was built around: every primitive
// is a rounded-box SDF on one instanced quad, so a frame is ONE draw call of
// N instances and the fragment shader is the same kernel `render/sdf.hpp`
// implements in C++. No tessellation, no per-shape pipelines, no state
// changes. The MSL lives in `render/shader_source.hpp` next to the C++ it
// mirrors, so the two cannot drift silently.
//
// Written against the Objective-C runtime rather than as an .mm file, for the
// same reason the Cocoa window is: mayag stays header-only and buildable with
// GCC, which has no Objective-C++ support and is the only compiler on macOS
// with C++26.

#include "../render/draw_list.hpp"
#include "../render/shader_source.hpp"
#include "backend.hpp"
#include "gpu_policy.hpp"
#include "tiled.hpp"   // Tiled::damage_keys, tile_size
#include "../core/diag.hpp"
#include "../core/sync.hpp"

#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>

// Public runtime entry points, but not declared by <objc/objc.h> on every SDK.
extern "C" void* objc_autoreleasePoolPush(void);
extern "C" void  objc_autoreleasePoolPop(void*);

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// The Blocks runtime (libSystem). Declared by hand: Apple's headers need the
// blocks extension, which GCC lacks.
extern "C" void*  _NSConcreteGlobalBlock[32];

#include <time.h>

namespace mayag::backend {
/// Host time in seconds: mach_absolute_time's clock, the one NSEvent
/// timestamps and -[MTLDrawable presentedTime] are expressed in.
[[nodiscard]] inline double host_seconds() noexcept {
    return static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) * 1e-9;
}
}  // namespace mayag::backend

namespace mayag::backend {

namespace mtl {

/// Typed objc_msgSend. Same reasoning as the Cocoa window: the variadic
/// declaration has the wrong ABI for anything but integer arguments on
/// arm64, so the cast to an exact signature is mandatory, not stylistic.
template <typename Ret, typename... Args>
inline Ret msg(id self, SEL op, Args... args) {
    using Fn = Ret (*)(id, SEL, Args...);
    return reinterpret_cast<Fn>(&objc_msgSend)(self, op, args...);
}
template <typename Ret, typename... Args>
inline Ret msg_cls(Class cls, SEL op, Args... args) {
    using Fn = Ret (*)(Class, SEL, Args...);
    return reinterpret_cast<Fn>(&objc_msgSend)(cls, op, args...);
}

inline SEL sel(const char* n) { return sel_registerName(n); }

inline id nsstring(const char* s) {
    return msg_cls<id>(objc_getClass("NSString"), sel("stringWithUTF8String:"), s);
}
inline id nsstring(const std::string& s) { return nsstring(s.c_str()); }

/// MTLPixelFormatBGRA8Unorm_sRGB.
///
/// The _sRGB variant, not the plain one, and this is not cosmetic. Every
/// instance colour that reaches a backend is LINEAR premultiplied — that is
/// the contract `render/draw_list.hpp` sets and the software rasteriser
/// honours by running `encode_parallel` (a linear->sRGB transfer) over the
/// framebuffer on the way out.
///
/// A GPU surface has no such pass. With plain BGRA8Unorm the shader's linear
/// output is stored as if it were already encoded, and every colour comes out
/// far too dark: mid-grey 0.216 linear displays as 0.216 sRGB, which is 50%
/// grey rendered as 25% grey. Asking for the _sRGB format makes the hardware
/// do the encode on write and the decode on read, so blending still happens
/// in linear light exactly like the software path — the two backends agree
/// instead of merely resembling each other.
inline constexpr std::uint64_t pixel_format_bgra8_srgb = 81;

/// MTLResourceStorageModeShared: one allocation the CPU writes and the GPU
/// reads. On Apple silicon memory is unified, so there is no upload at all —
/// which is exactly why the instanced design is cheap here.
inline constexpr std::uint64_t storage_mode_shared = 0;

/// MTLLoadActionClear / MTLStoreActionStore.
inline constexpr std::uint64_t load_action_clear = 2;
inline constexpr std::uint64_t store_action_store = 1;
/// MTLLoadActionLoad (the damage path's kept canvas).
inline constexpr std::uint64_t load_action_load = 1;
/// MTLTextureUsageRenderTarget / MTLTextureUsageShaderRead.
inline constexpr std::uint64_t usage_render_target = 4, usage_shader_read = 1;

/// MTLPrimitiveTypeTriangleStrip.
///
/// FOUR, not three — three is MTLPrimitiveTypeTriangle. The enum runs
/// point, line, lineStrip, triangle, triangleStrip, so an off-by-one here is
/// both easy to write and nearly invisible: the draw call succeeds, Metal
/// reports no error, and every quad renders as the FIRST HALF of itself.
/// A rectangle comes out as the triangle through its top-left, top-right and
/// bottom-left corners, which at a glance still looks like "something drew".
/// Caught by diffing GPU output against the software rasteriser: the shape
/// was in the right place with the right colour and only 7739 of its 16000
/// pixels.
inline constexpr std::uint64_t primitive_triangle_strip = 4;

/// MTLSamplerMinMagFilterLinear / MTLSamplerAddressModeClampToEdge.
inline constexpr std::uint64_t filter_linear = 1;
inline constexpr std::uint64_t address_clamp_to_edge = 0;

/// A scoped autorelease pool.
///
/// Not optional, and its absence is invisible until it is fatal. Almost every
/// object a frame touches — the drawable, the command buffer, the render pass
/// descriptor — is returned AUTORELEASED. With no pool on the stack there is
/// nothing to drain them into, so a 60 fps app accumulates 180 live objects a
/// second, including drawables the display cannot reclaim. The window's event
/// loop drives the run loop by hand, so it never crosses AppKit's own pool
/// boundary either: this has to be here.
struct AutoreleasePool {
    AutoreleasePool() : token_{objc_autoreleasePoolPush()} {}
    ~AutoreleasePool() { objc_autoreleasePoolPop(token_); }
    AutoreleasePool(const AutoreleasePool&) = delete;
    AutoreleasePool& operator=(const AutoreleasePool&) = delete;
    void* token_;
};

}  // namespace mtl

// ── presentation feedback ────────────────────────────────────────────────
//
// `-[MTLDrawable addPresentedHandler:]` is the only way to learn when a frame
// actually reached the glass, and it takes an Objective-C BLOCK. GCC has no
// blocks, but the Block ABI is public and frozen (it is what clang emits):
// a header {isa, flags, reserved, invoke, descriptor} followed by captures.
// We build one by hand as a GLOBAL block (Block_copy returns it unchanged,
// Block_release is a no-op), and give it one capture: a pointer back to the
// sink. invoke() receives the block itself, so it can find that pointer.
//
// The handler runs on a Metal-owned thread. It only appends to a locked
// vector; the main thread drains it.
//
// A sink is IMMORTAL, deliberately: Metal Block_copy's the handler and
// Block_release's it after invoking, and _Block_release reads the block's
// flags word -- so the block's memory must outlive every handler Metal might
// still hold, including ones for frames queued when the window closed. One
// small object per window that ever attached Metal is the price; both its
// queues are capped, so a dead window's sink cannot grow.

/// What the caller wants echoed back for a frame. Host-clock seconds
/// (host_seconds(), the clock NSEvent timestamps and presentedTime use).
struct FrameTag {
    double input_s  = -1.0;   ///< oldest unshown input this frame shows; < 0 = none
    double read_s   = -1.0;   ///< when the app read that input
    double commit_s = 0.0;    ///< when the frame was handed over
    double target_s = 0.0;    ///< the vblank the frame was drawn to make; 0 = unknown
};

/// One frame's fate.
struct Presented {
    FrameTag tag;
    double   submit_s    = 0.0;   ///< when it was handed to Metal
    double   presented_s = 0.0;   ///< when it hit the display; 0 = dropped (replaced)
};

class PresentSink {
  public:
    static PresentSink* create() { return new PresentSink(); }   // never deleted, see above

    /// The block to hand to addPresentedHandler:.
    [[nodiscard]] id block() noexcept { return reinterpret_cast<id>(&block_); }

    void begin(unsigned long drawable_id, FrameTag tag, double submit_s) {
        frames_.with([](Frames& f, unsigned long did, Presented p) {
            // CAMetalLayer recycles a few drawables, and their ids. An entry whose
            // handler never fired is stale by the time its id comes round again;
            // left in place it would take this frame's presentation (and lose
            // its tag: the input that frame answers would never be measured).
            for (auto it = f.pending.begin(); it != f.pending.end(); ++it)
                if (it->first == did) {
                    if (f.done.size() < 1024) f.done.push_back(it->second);  // reported as dropped
                    f.pending.erase(it);
                    break;
                }
            // A handler that never fires (a layer torn down mid-flight) must not
            // make this grow without bound.
            if (f.pending.size() >= 64) f.pending.erase(f.pending.begin());
            f.pending.push_back({did, p});
        }, drawable_id, Presented{tag, submit_s, 0.0});
    }

    [[nodiscard]] std::vector<Presented> take() {
        return frames_.with([](Frames& f) { return std::exchange(f.done, {}); });
    }

    /// Drawables the display has given back so far (shown or replaced). It
    /// moving is the sign that nextDrawable has one to hand out again.
    [[nodiscard]] std::uint64_t returned() {
        return frames_.read([](const Frames& f) { return f.returned; });
    }

  private:
    struct Frames {
        std::vector<std::pair<unsigned long, Presented>> pending;
        std::vector<Presented>                           done;
        std::uint64_t                                    returned = 0;
    };
    struct Descriptor {
        unsigned long reserved;
        unsigned long size;
        const char*   signature;
    };
    struct Block {
        void*             isa;
        int               flags;
        int               reserved;
        void            (*invoke)(Block*, id);
        const Descriptor* descriptor;
        PresentSink*      sink;        // the one capture
    };
    static constexpr int kBlockIsGlobal     = 1 << 28;
    static constexpr int kBlockHasSignature = 1 << 30;
    static inline const Descriptor kDescriptor{0, sizeof(Block), "v16@?0@8"};

    PresentSink() {
        block_ = Block{&_NSConcreteGlobalBlock, kBlockIsGlobal | kBlockHasSignature, 0,
                       &invoke, &kDescriptor, this};
    }

    static void invoke(Block* b, id drawable) {
        PresentSink* s = b->sink;
        const double t   = mtl::msg<double>(drawable, mtl::sel("presentedTime"));
        const auto   did = mtl::msg<unsigned long>(drawable, mtl::sel("drawableID"));
        s->frames_.with([](Frames& f, unsigned long shown, double at) {
            ++f.returned;
            for (auto it = f.pending.begin(); it != f.pending.end(); ++it) {
                if (it->first != shown) continue;
                it->second.presented_s = at;
                if (f.done.size() < 1024) f.done.push_back(it->second);
                f.pending.erase(it);
                break;
            }
        }, did, t);
    }

    Block        block_{};
    Cell<Frames> frames_;   // Apple's thread calls invoke(); the UI thread the rest
};

/// A Metal rendering device bound to a CAMetalLayer.
///
/// Implements the same four-method `Device` interface as the software
/// backend, so selecting it changes nothing above the seam.
class MetalDevice {
  public:
    /// Attach to a view's layer. Returns false when Metal is unavailable —
    /// a VM, a headless session, an unsupported GPU — and the caller falls
    /// through to software.
    [[nodiscard]] bool attach(id view, float dpi_scale) {
        using namespace mtl;

        // Swap the view's layer for a CAMetalLayer.
        //
        // This is what removes the CPU blit entirely: instead of rasterising
        // into a buffer, wrapping it in a CGImage and handing that to Core
        // Animation, the GPU renders directly into a drawable the compositor
        // already owns.
        const id layer = msg_cls<id>(objc_getClass("CAMetalLayer"), sel("layer"));
        if (!attach_layer(layer, dpi_scale)) return false;
        msg<void>(view, sel("setWantsLayer:"), static_cast<BOOL>(YES));
        msg<void>(view, sel("setLayer:"), layer_);
        return true;
    }

    /// Attach to a CAMetalLayer that is there already: a UIView's own, which
    /// cannot be swapped. The caller keeps it alive while this device draws.
    [[nodiscard]] bool attach_layer(id layer, float dpi_scale) {
        using namespace mtl;

        device_ = create_system_default_device();
        if (device_ == nullptr) return false;

        queue_ = msg<id>(device_, sel("newCommandQueue"));
        if (queue_ == nullptr) return false;

        layer_ = layer;
        if (layer_ == nullptr) return false;

        msg<void>(layer_, sel("setDevice:"), device_);
        msg<void>(layer_, sel("setPixelFormat:"), pixel_format_bgra8_srgb);
        // framebufferOnly: the drawable is only ever rendered to -- unless
        // the damage path copies its kept canvas into it
        msg<void>(layer_, sel("setFramebufferOnly:"), static_cast<BOOL>(damage_on() ? NO : YES));
        msg<void>(layer_, sel("setContentsScale:"), static_cast<double>(dpi_scale));

        // `presentsWithTransaction = NO` lets the drawable be presented
        // immediately rather than waiting for the next Core Animation
        // transaction — one of the two places a full refresh of latency
        // hides.
        msg<void>(layer_, sel("setPresentsWithTransaction:"), static_cast<BOOL>(NO));

        // The other place: display sync. With it ON, every presented drawable
        // queues FIFO behind the ones before it, so a frame drawn late in a
        // refresh to carry the newest input waits behind the early one. OFF,
        // in a window, WindowServer simply composites whichever drawable is
        // newest at its next refresh -- mailbox semantics, no tearing (the
        // compositor owns scanout; only a direct-to-display fullscreen layer
        // could tear). The host paces draws to at most two per refresh, so
        // this never turns into an unthrottled render loop.
        // MAYAG_PRESENT=fifo restores the queued behaviour for comparison.
        fifo_ = gpu_policy::present_mode() == gpu_policy::Present::fifo;
        if (msg<BOOL>(layer_, sel("respondsToSelector:"), sel("setDisplaySyncEnabled:")))
            msg<void>(layer_, sel("setDisplaySyncEnabled:"), static_cast<BOOL>(fifo_ ? YES : NO));
        else fifo_ = true;   // (iOS: always in step with the display)

        // Every pixel is written (the pass clears to an opaque background), so
        // tell Core Animation: an opaque layer skips the blend in WindowServer's
        // composite, and is what makes a fullscreen window eligible for direct
        // scanout. A translucent window says so (set_transparent).
        msg<void>(layer_, sel("setOpaque:"), static_cast<BOOL>(transparent_ ? NO : YES));

        if (sink_ == nullptr) sink_ = PresentSink::create();

        if (!build_pipeline()) return false;
        if (!build_sampler()) return false;

        dpi_ = dpi_scale;
        valid_ = true;
        return true;
    }

    /// Bring up a device with NO window, for offscreen rendering.
    ///
    /// `attach` needs a view because it swaps in a CAMetalLayer; a
    /// correctness test needs neither. Splitting them lets CI verify the GPU
    /// output on a headless machine, which is the only place the check will
    /// actually be run often enough to catch a regression.
    [[nodiscard]] bool init_offscreen() {
        using namespace mtl;
        device_ = create_system_default_device();
        if (device_ == nullptr) return false;
        queue_ = msg<id>(device_, sel("newCommandQueue"));
        if (queue_ == nullptr) return false;
        if (!build_pipeline()) return false;
        if (!build_sampler()) return false;
        return true;
    }

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    /// What the screen shows is not known any more: the next frame is drawn whole.
    void forget_screen() noexcept { canvas_ok_ = false; content_changed_ = true; }

    void resize(Vec2 logical, float dpi_scale) {
        if (!valid_) return;
        if (logical != viewport_ || dpi_scale != dpi_) content_changed_ = true;
        dpi_ = dpi_scale;
        struct { double w, h; } size{static_cast<double>(logical.x * dpi_scale), static_cast<double>(logical.y * dpi_scale)};
        mtl::msg<void>(layer_, mtl::sel("setDrawableSize:"), size);
        mtl::msg<void>(layer_, mtl::sel("setContentsScale:"), static_cast<double>(dpi_scale));
        viewport_ = logical;
    }

    /// The screen would change even for an identical draw list: a resize, or
    /// a texture's pixels changed (an image, the atlas). Same contract as
    /// VulkanDevice::needs_present -- the window skips a frame only when
    /// neither the list nor this says anything moved.
    [[nodiscard]] bool needs_present() const noexcept { return content_changed_; }
    /// A newer frame replaces one still queued (displaySyncEnabled off: the
    /// layer shows the newest drawable at the next refresh), so drawing again
    /// never delays the screen. MAYAG_PRESENT=fifo turns this off.
    [[nodiscard]] bool replaces_queued() const noexcept { return valid_ && !fifo_; }
    /// The last frame submitted is still on the GPU. A frame encoded now
    /// would queue behind it -- and with input arriving faster than the GPU
    /// drains (a 125 Hz mouse over a translucent, glossy window: 10-20 ms of
    /// GPU a frame), the queue filled to every drawable, nextDrawable blocked
    /// the main thread, and each hover reached the screen 50-100 ms late.
    /// The window reports this as a full queue, so the host holds the draw
    /// and the next one carries the freshest input instead.
    /// `frames`: so many of the last ones are (its queue is in order).
    [[nodiscard]] bool busy(std::size_t frames = 1) const noexcept {
        const id c = ring_[(slot_ + ring_size + 1 - std::clamp<std::size_t>(frames, 1, ring_size)) % ring_size].last_cmd;
        return c != nullptr && mtl::msg<std::uint64_t>(c, mtl::sel("status")) < 4;   // < MTLCommandBufferStatusCompleted
    }
    /// Returns once the GPU is done with every frame submitted (its one queue is in order).
    void finish() const noexcept {
        if (busy()) mtl::msg<void>(ring_[slot_].last_cmd, mtl::sel("waitUntilCompleted"));
    }

    /// What became of a submitted frame.
    enum class Submit : std::uint8_t {
        drawn,         ///< on its way to the screen
        unchanged,     ///< no pixel would differ: nothing drawn or presented
        no_drawable,   ///< nothing to draw into: the frame is still OWED, ask again
    };
    /// After no_drawable: has the display given one back since? Asking
    /// nextDrawable before that blocks the caller for up to a second.
    [[nodiscard]] bool drawable_returned() const { return sink_ == nullptr || sink_->returned() != returned_before_; }

    /// Render one frame: one draw call per batch, each with its own scissor.
    ///
    /// The drawables come back from ANOTHER PROCESS, the window server. When
    /// it holds them all (a display asleep or unplugged, a stall) nextDrawable
    /// gives up after a second and there is none: no_drawable, which is not
    /// `unchanged` -- taking one for the other left the old picture up.
    ///
    /// The earlier version issued a single draw for the whole list and never
    /// set a scissor rect. That is wrong in a way nothing catches: a scroll
    /// viewport's clip lives in `Batch::clip`, so ignoring it lets list rows
    /// paint straight over the header and off the window. A typical frame is
    /// still 1-3 batches, so honouring the clip costs a draw call, not a pass.
    ///
    /// Damage. The frame is drawn into a canvas the device keeps, and only
    /// where it changed: the tiles whose inputs moved (Tiled::damage_keys,
    /// the software path's own test) are cleared and re-shaded, the rest
    /// keep last frame's pixels, and the canvas is copied to the drawable.
    /// A GPU pays for pixels shaded, and a terminal frame is a handful of
    /// window-sized layers under the text: hovering a scrollbar, blinking a
    /// cursor or a spinner re-shaded all of them, 1920x1200 every time (on
    /// an M1 at the clocks a light load runs it, 3-8 ms of GPU a frame).
    /// Bit-identical to drawing it all: every pixel is the same function of
    /// the same inputs. MAYAG_GPU_DAMAGE=0 draws every pixel every frame.
    ///
    /// While most of the frame changes every time (a scroll, a flood of output)
    /// the canvas saves nothing and its copy costs: such frames go straight to
    /// the drawable (goes_direct), and so do frames that are cheaper drawn than
    /// kept (is_light). The next other one draws the canvas whole, once.
    ///
    /// `prev`: the list of the last submit that came back drawn or unchanged,
    /// if the caller still has it: the damage is then found from what differs
    /// between the two instead of by hashing the whole frame.
    [[nodiscard]] Submit submit(const DrawList& list, Color<Srgb> clear, FrameTag tag = {}, const DrawList* prev = nullptr) {
        using namespace mtl;
        AutoreleasePool pool;
        if (!valid_) return Submit::unchanged;
        if (list.empty()) { canvas_ok_ = false; return present_empty(clear, tag) ? Submit::drawn : Submit::no_drawable; }

        const double t0 = gpu_timing() ? host_seconds() : 0.0;
        const int pw = static_cast<int>(std::lround(viewport_.x * dpi_)), ph = static_cast<int>(std::lround(viewport_.y * dpi_));
        Rect region{0.0f, 0.0f, static_cast<float>(pw), static_cast<float>(ph)};
        if (damage_on()) {
            const auto r = damage_region(list, clear, pw, ph, prev);
            if (!r) {   // every tile as it is on screen
                content_changed_ = false;   // the keys saw the textures too: what changed in them doesn't show
                accept_keys();
                return Submit::unchanged;
            }
            region = *r;
        }
        id drawable = next_drawable();
        if (drawable == nullptr) return Submit::no_drawable;
        const double t1 = gpu_timing() ? host_seconds() : 0.0;
        track(drawable, tag);

        id texture = msg<id>(drawable, sel("texture"));
        const int tw = static_cast<int>(msg<std::uint64_t>(texture, sel("width"))), th = static_cast<int>(msg<std::uint64_t>(texture, sel("height")));
        if (damage_on() && goes_direct(list, region, tw, th)) {
            encode_pass(texture, list, clear, viewport_.x * dpi_, viewport_.y * dpi_, drawable, /*wait=*/false);
            accept_keys();
            canvas_behind_ = true;
            damage_px_ += static_cast<double>(pw) * ph;
        } else if (damage_on() && ensure_canvas(tw, th)) {
            if (!canvas_ok_ || canvas_behind_) region = Rect{0.0f, 0.0f, static_cast<float>(pw), static_cast<float>(ph)};
            encode_pass(canvas_, list, clear, viewport_.x * dpi_, viewport_.y * dpi_, drawable, /*wait=*/false, &region, texture);
            accept_keys();
            canvas_ok_ = true;
            canvas_behind_ = false;
            damage_px_ += static_cast<double>(region.size.x) * static_cast<double>(region.size.y);
        } else {
            encode_pass(texture, list, clear, viewport_.x * dpi_, viewport_.y * dpi_, drawable, /*wait=*/false);
            canvas_ok_ = false;
            damage_px_ += static_cast<double>(pw) * ph;
        }
        if (gpu_timing()) {
            const double t2 = host_seconds();
            timing_.drawable += t1 - t0; timing_.encode += t2 - t1; ++timing_.frames;
            if (t2 - timing_.since > 1.0) {
                const double n = std::max(1, timing_.frames), g = std::max(1, timing_.gpu_n);
                ::mayag::diag::say("metal: %d frames  damage+nextDrawable %.2f  encode %.2f (ring wait %.2f)  gpu %.2f ms  shaded %.0f%% of %dx%d px\n",
                                   timing_.frames, timing_.drawable / n * 1e3, timing_.encode / n * 1e3, timing_.ring_wait / n * 1e3,
                                   timing_.gpu / g * 1e3, 100.0 * damage_px_ / (n * pw * ph), pw, ph);
                timing_ = {};
                timing_.since = t2;
                damage_px_ = 0.0;
            }
        }
        return Submit::drawn;
    }

    // MAYAG_GPU_TIMING=1: where a frame's time goes, once a second.
    static bool gpu_timing() { static const bool on = std::getenv("MAYAG_GPU_TIMING") != nullptr; return on; }
    struct Timing { double drawable = 0, encode = 0, ring_wait = 0, gpu = 0, since = 0; int frames = 0, gpu_n = 0; } timing_{};
    double last_gpu_ms_ = 0.0;
    double damage_px_ = 0.0;   ///< pixels shaded since the last timing report
    /// The GPU's own time for the last offscreen pass (render_offscreen), ms.
    [[nodiscard]] double last_gpu_ms() const noexcept { return last_gpu_ms_; }

    static bool damage_on() {
        static const bool on = [] { const char* e = std::getenv("MAYAG_GPU_DAMAGE"); return e == nullptr || *e != '0'; }();
        return on;
    }

    /// The damage path's region for a pw x ph frame of `list`: the tiles
    /// that changed, as one rect (the whole frame when the canvas can't vouch
    /// for anything); nullopt when no tile did. The new keys wait in
    /// next_keys_ for the frame to be drawn.
    ///
    /// Given the frame before (`prev`), what differs between the two lists
    /// already bounds the change. Hashing says it finer -- a list shifted by
    /// one shape near its start differs all the way down, its tiles don't --
    /// so a small change steps the keys. But a screen that scrolls changes
    /// every tile, and hashing them all to learn that was a quarter of a
    /// scrolling frame's CPU. So when much changed the hash is asked now and then, less
    /// and less often while it says no more than the lists do; between, the
    /// keys are left stale and the lists alone answer.
    [[nodiscard]] std::optional<Rect> damage_region(const DrawList& list, Color<Srgb> clear, int pw, int ph, const DrawList* prev = nullptr) {
        const Rect whole{0.0f, 0.0f, static_cast<float>(pw), static_cast<float>(ph)};
        const auto version = [this](std::uint32_t t) { const auto it = tex_version_.find(t); return it == tex_version_.end() ? std::uint64_t{0} : it->second; };
        const auto hash_all = [&] { last_hashed_ = true; Tiled::damage_keys(list, pw, ph, clear, atlas_epoch_, version, next_keys_, damage_scratch_); };
        const int tiles_x = (pw + tile_size - 1) / tile_size;
        const auto rect_of = [&](int x0, int y0, int x1, int y1) -> std::optional<Rect> {   // of tiles, inclusive
            if (x1 < 0) return std::nullopt;
            return Rect{static_cast<float>(x0 * tile_size), static_cast<float>(y0 * tile_size),
                        static_cast<float>(std::min((x1 + 1) * tile_size, pw) - x0 * tile_size),
                        static_cast<float>(std::min((y1 + 1) * tile_size, ph) - y0 * tile_size)};
        };
        const auto moved_keys = [&]() -> std::optional<Rect> {
            int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
            for (std::size_t i = 0; i < next_keys_.size(); ++i)
                if (next_keys_[i] == 0 || next_keys_[i] != keys_[i]) {
                    const int tx = static_cast<int>(i) % tiles_x, ty = static_cast<int>(i) / tiles_x;
                    x0 = std::min(x0, tx); y0 = std::min(y0, ty); x1 = std::max(x1, tx); y1 = std::max(y1, ty);
                }
            return rect_of(x0, y0, x1, y1);
        };
        const auto area = [](const std::optional<Rect>& r) { return r ? r->size.x * r->size.y : 0.0f; };
        const bool kept = canvas_ok_ && canvas_w_ == pw && canvas_h_ == ph;
        next_basis_ = KeyBasis{clear, atlas_epoch_, tex_serial_};
        last_stepped_ = last_hashed_ = false;
        if (kept && prev != nullptr && next_basis_ == basis_) {
            if (const auto diff = Tiled::damage_diff(list, *prev, pw, ph, damage_scratch_); diff.known) {
                last_stepped_ = true;
                const auto bound = rect_of(diff.x0, diff.y0, diff.x1, diff.y1);
                next_fresh_ = false;
                if (keys_fresh_ && diff.few) {
                    next_keys_ = keys_;
                    next_fresh_ = true;
                    Tiled::damage_step(diff, list, pw, ph, clear, atlas_epoch_, version, next_keys_, damage_scratch_);
                    return moved_keys();
                }
                if (!diff.few && hash_pause_ > 0) { --hash_pause_; calm_ = 0; return bound; }
                if (keys_fresh_) {   // much changed, and there are keys to compare with: does hashing say more?
                    hash_all();
                    next_fresh_ = true;
                    const auto finer = moved_keys();
                    hash_wait_ = area(finer) * 2.0f > area(bound) ? std::min(hash_wait_ * 2, 32) : 1;
                    hash_pause_ = hash_wait_ > 1 ? hash_wait_ : 0;
                    return finer;
                }
                // stale keys: made afresh to ask again next frame, or once
                // things have settled to small changes
                if (!diff.few || ++calm_ >= 8) { hash_all(); next_fresh_ = true; calm_ = 0; }
                return bound;
            }
        }
        hash_all();
        next_fresh_ = true;
        if (!kept || !keys_fresh_ || keys_.size() != next_keys_.size()) return whole;
        return moved_keys();
    }

    /// render_offscreen through the window's damage path: a canvas kept from
    /// call to call, only the tiles that changed re-shaded, then read back.
    /// What a test holds against a full draw of the same list (they must be
    /// identical); `drawn` gets the region re-shaded (empty: none). `prev`:
    /// the list of the call before, as submit()'s.
    [[nodiscard]] std::vector<std::uint8_t>
    render_offscreen_damaged(const DrawList& list, Color<Srgb> clear, int w, int h, Rect* drawn = nullptr, const DrawList* prev = nullptr) {
        using namespace mtl;
        AutoreleasePool pool;
        if (device_ == nullptr || w <= 0 || h <= 0 || !ensure_canvas(w, h)) return {};
        const auto r = damage_region(list, clear, w, h, prev);
        if (drawn != nullptr) *drawn = r ? *r : Rect{};
        id desc = msg_cls<id>(objc_getClass("MTLTextureDescriptor"), sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
                              pixel_format_bgra8_srgb, static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), static_cast<BOOL>(NO));
        if (desc == nullptr) return {};
        msg<void>(desc, sel("setUsage:"), usage_render_target | usage_shader_read);
        msg<void>(desc, sel("setStorageMode:"), static_cast<std::uint64_t>(0));
        id out = msg<id>(device_, sel("newTextureWithDescriptor:"), desc);
        if (out == nullptr) return {};
        const Vec2 saved_vp = viewport_;
        const float saved_dpi = dpi_;
        viewport_ = Vec2{static_cast<float>(w), static_cast<float>(h)};
        dpi_ = 1.0f;
        // nothing new: a one-pixel redraw of what is there, to copy the canvas out
        Rect region = r ? *r : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        last_direct_ = goes_direct(list, region, w, h);
        if (last_direct_) encode_pass(out, list, clear, static_cast<float>(w), static_cast<float>(h), nullptr, /*wait=*/true);
        else {
            if (canvas_behind_) region = Rect{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
            encode_pass(canvas_, list, clear, static_cast<float>(w), static_cast<float>(h), nullptr, /*wait=*/true, &region, out);
        }
        accept_keys();
        canvas_ok_ = true;
        canvas_behind_ = last_direct_;
        viewport_ = saved_vp;
        dpi_ = saved_dpi;
        std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4);
        struct { std::uint64_t x, y, z, w, h, d; } rg{0, 0, 0, static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), 1};
        msg<void>(out, sel("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px.data(), static_cast<std::uint64_t>(w) * 4, rg,
                  static_cast<std::uint64_t>(0));
        msg<void>(out, sel("release"));
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) std::swap(px[i], px[i + 2]);   // BGRA -> RGBA
        return px;
    }

    /// Encode and submit one render pass. Shared by the window path and the
    /// offscreen path so the thing CI verifies is the thing the window runs —
    /// a correctness test against a parallel implementation proves nothing.
    ///
    /// `region` (the damage path): draw only there, into a `target` that
    /// keeps its pixels -- cleared by a quad and every scissor cut to it --
    /// then copy the whole target to `copy_to`, the drawable.
    void encode_pass(id target, const DrawList& list, Color<Srgb> clear,
                     float vw, float vh, id present_drawable, bool wait,
                     const Rect* region = nullptr, id copy_to = nullptr) {
        using namespace mtl;

        upload_draws(list, vw, vh, region);

        id desc = msg_cls<id>(objc_getClass("MTLRenderPassDescriptor"),
                              sel("renderPassDescriptor"));
        id attachments = msg<id>(desc, sel("colorAttachments"));
        id color0 = msg<id>(attachments, sel("objectAtIndexedSubscript:"),
                            static_cast<std::uint64_t>(0));

        msg<void>(color0, sel("setTexture:"), target);
        // the damage path keeps what is outside its region (load); all of it new: nothing to load
        const bool whole = region == nullptr || (region->left() <= 0.0f && region->top() <= 0.0f &&
                                                 region->right() >= vw && region->bottom() >= vh);
        msg<void>(color0, sel("setLoadAction:"), whole ? load_action_clear : load_action_load);
        msg<void>(color0, sel("setStoreAction:"), store_action_store);

        // Clear in LINEAR light, because the surface is sRGB-encoded on
        // write. Passing the sRGB value would double-encode the background.
        // Premultiplied: a see-through window clears to its alpha.
        const auto c = clear_value(clear);
        msg<void>(color0, sel("setClearColor:"), c);

        id cmd = msg<id>(queue_, sel("commandBuffer"));
        id enc = msg<id>(cmd, sel("renderCommandEncoderWithDescriptor:"), desc);

        const Vec4 clear_color{static_cast<float>(c.r), static_cast<float>(c.g), static_cast<float>(c.b), static_cast<float>(c.a)};
        // the region's bounds (the damage path), in whole pixels
        std::uint64_t rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
        if (region != nullptr) {
            rx0 = static_cast<std::uint64_t>(std::max(region->left(), 0.0f));
            ry0 = static_cast<std::uint64_t>(std::max(region->top(), 0.0f));
            rx1 = static_cast<std::uint64_t>(std::min(region->right(), vw));
            ry1 = static_cast<std::uint64_t>(std::min(region->bottom(), vh));
        }

        msg<void>(enc, sel("setRenderPipelineState:"), pipeline_);
        msg<void>(enc, sel("setVertexBuffer:offset:atIndex:"),
                  instance_buffer_, static_cast<std::uint64_t>(0), static_cast<std::uint64_t>(0));

        struct { float x, y; } vp{vw, vh};
        msg<void>(enc, sel("setVertexBytes:length:atIndex:"),
                  &vp, sizeof(vp), static_cast<std::uint64_t>(1));

        if (atlas_texture_ != nullptr) {
            msg<void>(enc, sel("setFragmentTexture:atIndex:"),
                      atlas_texture_, static_cast<std::uint64_t>(0));
        }
        // The colour plane (emoji). Always bind something: an unbound slot
        // the shader declares samples zeros on some GPUs and faults on others.
        if (id ct = color_texture_ != nullptr ? color_texture_ : atlas_texture_; ct != nullptr) {
            msg<void>(enc, sel("setFragmentTexture:atIndex:"), ct, static_cast<std::uint64_t>(1));
        }
        if (sampler_ != nullptr) {
            msg<void>(enc, sel("setFragmentSamplerState:atIndex:"),
                      sampler_, static_cast<std::uint64_t>(0));
        }
        // Slot 2: the batch's image (image(id)). Bound per batch, only when
        // it changes; something is always bound (an empty slot faults).
        id fallback_image = color_texture_ != nullptr ? color_texture_ : atlas_texture_;
        id bound_image = fallback_image;
        if (bound_image != nullptr)
            msg<void>(enc, sel("setFragmentTexture:atIndex:"), bound_image, static_cast<std::uint64_t>(2));

        id bound = pipeline_;
        const auto use = [&](id pipeline) { if (pipeline != bound) msg<void>(enc, sel("setRenderPipelineState:"), bound = pipeline); };
        const auto quads = [&](std::uint32_t first, std::uint32_t count) {
            msg<void>(enc, sel("drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:"), primitive_triangle_strip,
                      static_cast<std::uint64_t>(0), static_cast<std::uint64_t>(4), static_cast<std::uint64_t>(count), static_cast<std::uint64_t>(first));
        };
        const auto fill = [&](const Hollow& h, const Vec4& color, bool as_is) {
            use(as_is ? fill_pipeline_ : fill_blend_pipeline_);
            msg<void>(enc, sel("setVertexBytes:length:atIndex:"), &h, sizeof(h), static_cast<std::uint64_t>(2));
            msg<void>(enc, sel("setFragmentBytes:length:atIndex:"), &color, sizeof(color), static_cast<std::uint64_t>(0));
            quads(0, h.deep.y > h.edge.y || h.deep.w < h.edge.w ? 3 : 1);
        };

        // the region's own clear, written as is: the value a clear load writes
        if (!whole && rx1 > rx0 && ry1 > ry0) {
            msg<void>(enc, sel("setScissorRect:"), ScissorRect{rx0, ry0, rx1 - rx0, ry1 - ry0});
            const Vec4 all{static_cast<float>(rx0), static_cast<float>(ry0), static_cast<float>(rx1), static_cast<float>(ry1)};
            fill(Hollow{all, all}, clear_color, true);
        }

        for (const Draw& batch : draws_) {
            msg<void>(enc, sel("setScissorRect:"), batch.cut);
            if (batch.texture != 0) {
                const auto img = images_.find(batch.texture);
                id want = img != images_.end() ? img->second.texture : fallback_image;
                if (want != nullptr && want != bound_image) {
                    msg<void>(enc, sel("setFragmentTexture:atIndex:"), want, static_cast<std::uint64_t>(2));
                    bound_image = want;
                }
            }

            if (!batch.hollow) { use(pipeline_); quads(batch.first, batch.count); continue; }
            const Hollow& h = *batch.hollow;
            const float l = static_cast<float>(batch.cut.x), t = static_cast<float>(batch.cut.y);
            const float r = static_cast<float>(batch.cut.x + batch.cut.w), b = static_cast<float>(batch.cut.y + batch.cut.h);
            if (!(l >= h.edge.x && r <= h.edge.z && t >= h.deep.y && b <= h.deep.w) &&
                !(l >= h.deep.x && r <= h.deep.z && t >= h.edge.y && b <= h.edge.w)) {   // (else no more of it is in view than that)
                use(rim_pipeline_);
                msg<void>(enc, sel("setVertexBytes:length:atIndex:"), &h, sizeof(h), static_cast<std::uint64_t>(2));
                quads(0, 8);
            }
            if (batch.color.w > 0.0f) fill(h, batch.color, batch.color.w >= 1.0f);
        }

        msg<void>(enc, sel("endEncoding"));
        if (copy_to != nullptr) {   // the kept canvas, all of it, to the drawable
            id blit = msg<id>(cmd, sel("blitCommandEncoder"));
            msg<void>(blit, sel("copyFromTexture:toTexture:"), target, copy_to);
            msg<void>(blit, sel("endEncoding"));
        }
        if (present_drawable != nullptr) {
            msg<void>(cmd, sel("presentDrawable:"), present_drawable);
            content_changed_ = false;   // the screen now has every change made so far
        }
        msg<void>(cmd, sel("commit"));
        if (present_drawable != nullptr) flush_core_animation();
        retire_slot(cmd);
        if (wait) {
            msg<void>(cmd, sel("waitUntilCompleted"));
            last_gpu_ms_ = (msg<double>(cmd, sel("GPUEndTime")) - msg<double>(cmd, sel("GPUStartTime"))) * 1e3;
        }

        last_draw_calls_ = static_cast<std::uint32_t>(draws_.size());
        last_instances_  = static_cast<std::uint32_t>(list.size());
    }

    /// Upload the glyph atlas. Called when its generation changes.
    ///
    /// Guarded on the DEVICE, not on `valid_`. `valid_` means "attached to a
    /// window", and creating a texture needs no window at all — gating this
    /// on it made every offscreen render silently skip the upload, so text
    /// came out blank while boxes and circles were perfect. Resource
    /// ownership follows the device; only presentation follows the layer.
    /// Image `key` (image(key) in a view): straight RGBA8, sRGB-encoded, as
    /// mayag's ImageData is. Re-uploading at the same size rewrites it in
    /// place; a new size makes a new texture (frames in flight keep the old
    /// one alive: command buffers retain what they sample).
    void upload_texture(std::uint32_t key, const std::uint8_t* rgba, int w, int h) {
        using namespace mtl;
        if (device_ == nullptr || rgba == nullptr || w <= 0 || h <= 0 || key == 0) return;
        content_changed_ = true;
        touch_texture(key);
        auto& img = images_[key];
        if (img.texture == nullptr || img.w != w || img.h != h) {
            if (img.texture != nullptr) msg<void>(img.texture, sel("release"));
            id desc = msg_cls<id>(objc_getClass("MTLTextureDescriptor"),
                sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
                static_cast<std::uint64_t>(71),   // MTLPixelFormatRGBA8Unorm_sRGB
                static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), static_cast<BOOL>(NO));
            img.texture = msg<id>(device_, sel("newTextureWithDescriptor:"), desc);
            img.w = w;
            img.h = h;
        }
        if (img.texture == nullptr) return;
        struct { std::uint64_t x, y, z, w, h, d; } region{
            0, 0, 0, static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), 1};
        msg<void>(img.texture, sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
                  region, static_cast<std::uint64_t>(0), rgba, static_cast<std::uint64_t>(w) * 4);
    }

    /// Rewrite rectangles (x, y, w, h) of image `key` (already w x h) from
    /// `packed`: each rect's rows tight, rect after rect. false: no such
    /// image at that size, or sizes that do not add up.
    bool update_image_regions(std::uint32_t key, int w, int h, const std::vector<std::array<int, 4>>& rects,
                              const std::vector<std::uint8_t>& packed) {
        using namespace mtl;
        const auto it = images_.find(key);
        if (it == images_.end() || it->second.texture == nullptr || it->second.w != w || it->second.h != h)
            return false;
        std::size_t need = 0;
        for (const auto& r : rects) {
            if (r[0] < 0 || r[1] < 0 || r[2] <= 0 || r[3] <= 0 || r[0] + r[2] > w || r[1] + r[3] > h) return false;
            need += static_cast<std::size_t>(r[2]) * static_cast<std::size_t>(r[3]) * 4;
        }
        if (need != packed.size()) return false;
        content_changed_ = true;
        touch_texture(key);
        std::size_t at = 0;
        for (const auto& r : rects) {
            struct { std::uint64_t x, y, z, w, h, d; } region{
                static_cast<std::uint64_t>(r[0]), static_cast<std::uint64_t>(r[1]), 0,
                static_cast<std::uint64_t>(r[2]), static_cast<std::uint64_t>(r[3]), 1};
            msg<void>(it->second.texture, sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), region,
                      static_cast<std::uint64_t>(0), packed.data() + at, static_cast<std::uint64_t>(r[2]) * 4);
            at += static_cast<std::size_t>(r[2]) * static_cast<std::size_t>(r[3]) * 4;
        }
        return true;
    }

    /// Rows y..y+h (columns x..x+w) of image `key` take what was at row + dy,
    /// on the GPU: the pixels already there move, nothing crosses from the
    /// CPU. Through a scratch texture (a blit cannot read and write
    /// overlapping parts of one texture). Ordered on the queue ahead of the
    /// next frame's draw, and ahead of any replaceRegion after it (waits).
    bool move_image_rows(std::uint32_t key, int x, int y, int w, int h, int dy) {
        using namespace mtl;
        const auto it = images_.find(key);
        if (it == images_.end() || it->second.texture == nullptr || w <= 0 || h <= 0) return false;
        const int iw = it->second.w, ih = it->second.h;
        if (x < 0 || y < 0 || x + w > iw || y + h > ih || y + dy < 0 || y + h + dy > ih) return false;
        if (scratch_ == nullptr || scratch_w_ < w || scratch_h_ < h) {
            if (scratch_ != nullptr) msg<void>(scratch_, sel("release"));
            id desc = msg_cls<id>(objc_getClass("MTLTextureDescriptor"),
                                  sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
                                  static_cast<std::uint64_t>(71), static_cast<std::uint64_t>(std::max(w, iw)),
                                  static_cast<std::uint64_t>(std::max(h, ih)), static_cast<BOOL>(NO));
            msg<void>(desc, sel("setStorageMode:"), static_cast<std::uint64_t>(2));  // private: GPU only
            scratch_ = msg<id>(device_, sel("newTextureWithDescriptor:"), desc);
            if (scratch_ == nullptr) return false;
            scratch_w_ = std::max(w, iw);
            scratch_h_ = std::max(h, ih);
        }
        content_changed_ = true;
        touch_texture(key);
        struct Origin { std::uint64_t x, y, z; };
        struct Size { std::uint64_t w, h, d; };
        const Size size{static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), 1};
        id cmd = msg<id>(queue_, sel("commandBuffer"));
        id blit = msg<id>(cmd, sel("blitCommandEncoder"));
        const SEL copy = sel("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:"
                             "toTexture:destinationSlice:destinationLevel:destinationOrigin:");
        msg<void>(blit, copy, it->second.texture, std::uint64_t{0}, std::uint64_t{0},
                  Origin{static_cast<std::uint64_t>(x), static_cast<std::uint64_t>(y + dy), 0}, size, scratch_,
                  std::uint64_t{0}, std::uint64_t{0}, Origin{0, 0, 0});
        msg<void>(blit, copy, scratch_, std::uint64_t{0}, std::uint64_t{0}, Origin{0, 0, 0}, size, it->second.texture,
                  std::uint64_t{0}, std::uint64_t{0},
                  Origin{static_cast<std::uint64_t>(x), static_cast<std::uint64_t>(y), 0});
        msg<void>(blit, sel("endEncoding"));
        msg<void>(cmd, sel("commit"));
        // replaceRegion (the tiles after this move) is a CPU write, not on
        // the queue: the move must be done before it lands.
        msg<void>(cmd, sel("waitUntilCompleted"));
        return true;
    }

    /// An image's pixels as the GPU holds them (RGBA bytes), for checking.
    [[nodiscard]] std::vector<std::uint8_t> read_image(std::uint32_t key) {
        using namespace mtl;
        std::vector<std::uint8_t> out;
        const auto it = images_.find(key);
        if (it == images_.end() || it->second.texture == nullptr) return out;
        const int w = it->second.w, h = it->second.h;
        out.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
        // Anything queued against it (a move) finishes first.
        id cmd = msg<id>(queue_, sel("commandBuffer"));
        msg<void>(cmd, sel("commit"));
        msg<void>(cmd, sel("waitUntilCompleted"));
        struct { std::uint64_t x, y, z, w, h, d; } region{0, 0, 0, static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), 1};
        msg<void>(it->second.texture, sel("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), out.data(),
                  static_cast<std::uint64_t>(w) * 4, region, static_cast<std::uint64_t>(0));
        return out;
    }

    void release_texture(std::uint32_t key) {
        using namespace mtl;
        const auto it = images_.find(key);
        if (it == images_.end()) return;
        content_changed_ = true;
        touch_texture(key);
        if (it->second.texture != nullptr) msg<void>(it->second.texture, sel("release"));
        images_.erase(it);
    }

    void upload_atlas(const std::uint8_t* pixels, int width, int height) {
        using namespace mtl;
        if (device_ == nullptr || pixels == nullptr || width <= 0 || height <= 0) return;
        content_changed_ = true;

        if (atlas_texture_ == nullptr || atlas_w_ != width || atlas_h_ != height) {
            id desc = msg_cls<id>(objc_getClass("MTLTextureDescriptor"),
                sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
                static_cast<std::uint64_t>(10),   // MTLPixelFormatR8Unorm
                static_cast<std::uint64_t>(width), static_cast<std::uint64_t>(height),
                static_cast<BOOL>(NO));
            atlas_texture_ = msg<id>(device_, sel("newTextureWithDescriptor:"), desc);
            atlas_w_ = width;
            atlas_h_ = height;
        }
        if (atlas_texture_ == nullptr) return;

        struct { std::uint64_t x, y, z, w, h, d; } region{
            0, 0, 0, static_cast<std::uint64_t>(width), static_cast<std::uint64_t>(height), 1};
        msg<void>(atlas_texture_, sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
                  region, static_cast<std::uint64_t>(0), pixels,
                  static_cast<std::uint64_t>(width));
    }

    /// Upload only what changed since the last frame.
    ///
    /// Re-uploading a 1024x1024 atlas every frame is 1 MB of pointless
    /// traffic; text mostly does not change. Two signals make that cheap:
    /// `generation()` bumps on reallocation (upload everything), and
    /// `dirty_region()` reports the rect newly rasterised glyphs touched
    /// (upload just that). Both come from the atlas, so this stays correct
    /// without the backend tracking glyph identity.
    ///
    /// Templated on the atlas type so the GPU backend keeps no dependency on
    /// the font engine — backends see pixels, never typefaces.
    template <typename AtlasT>
    void sync_atlas(AtlasT& atlas) {
        using namespace mtl;
        if (device_ == nullptr) return;

        const bool realloc = !atlas_uploaded_ ||
                             atlas.generation() != atlas_generation_ ||
                             atlas.width() != atlas_w_ || atlas.height() != atlas_h_;

        if (realloc) {
            // A new generation means glyphs MOVED. Writing them into the
            // texture the previous frame is still sampling on the GPU (CPU
            // replaceRegion is not ordered against in-flight command
            // buffers) shows that frame with half-moved glyphs: flicker.
            // So a new generation gets a NEW texture; the old one lives until
            // the command buffers that reference it complete (they retain it).
            if (atlas_texture_ != nullptr && atlas_uploaded_) {
                msg<void>(atlas_texture_, sel("release"));
                atlas_texture_ = nullptr;
            }
            upload_atlas(atlas.pixels().data(), atlas.width(), atlas.height());
            atlas_generation_ = atlas.generation();
            atlas_uploaded_   = true;
            ++atlas_epoch_;   // glyphs on screen may have moved: no tile is what it was
            atlas.clear_dirty();
            sync_color(atlas, /*full=*/true);
            return;
        }

        const Rect& d = atlas.dirty_region();
        if (!d.empty()) {
            upload_region(atlas.pixels().data(), atlas.width(), d);
            atlas.clear_dirty();
        }
        sync_color(atlas, /*full=*/false);
    }

    /// The RGBA colour plane, mirroring the coverage plane: a new texture per
    /// atlas generation (glyphs moved), dirty sub-rect uploads otherwise.
    template <typename AtlasT>
    void sync_color(AtlasT& atlas, bool full) {
        using namespace mtl;
        if (!atlas.has_color()) return;
        const int w = atlas.width(), h = atlas.height();
        if (full || !atlas.color_dirty_region().empty()) content_changed_ = true;
        if (color_texture_ == nullptr || color_w_ != w || color_h_ != h || full) {
            ++atlas_epoch_;   // a new colour plane: re-shade everything once
            if (color_texture_ != nullptr) msg<void>(color_texture_, sel("release"));
            id desc = msg_cls<id>(objc_getClass("MTLTextureDescriptor"),
                sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
                static_cast<std::uint64_t>(71),   // MTLPixelFormatRGBA8Unorm_sRGB: emoji are sRGB images; decode to linear on sample
                static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), static_cast<BOOL>(NO));
            color_texture_ = msg<id>(device_, sel("newTextureWithDescriptor:"), desc);
            color_w_ = w;
            color_h_ = h;
            if (color_texture_ == nullptr) return;
            struct { std::uint64_t x, y, z, w, h, d; } region{0, 0, 0, static_cast<std::uint64_t>(w),
                                                               static_cast<std::uint64_t>(h), 1};
            msg<void>(color_texture_, sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), region,
                      static_cast<std::uint64_t>(0), atlas.color_pixels().data(), static_cast<std::uint64_t>(w) * 4);
            atlas.clear_color_dirty();
            return;
        }
        const Rect& r = atlas.color_dirty_region();
        if (r.empty()) return;
        const int x = std::max(0, static_cast<int>(r.left())), y = std::max(0, static_cast<int>(r.top()));
        const int rw = std::min(w - x, static_cast<int>(std::ceil(r.right())) - x);
        const int rh = std::min(h - y, static_cast<int>(std::ceil(r.bottom())) - y);
        if (rw > 0 && rh > 0) {
            struct { std::uint64_t x, y, z, w, h, d; } region{static_cast<std::uint64_t>(x), static_cast<std::uint64_t>(y), 0,
                                                               static_cast<std::uint64_t>(rw), static_cast<std::uint64_t>(rh), 1};
            const std::uint8_t* origin = atlas.color_pixels().data() + (static_cast<std::size_t>(y) * w + x) * 4;
            msg<void>(color_texture_, sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), region,
                      static_cast<std::uint64_t>(0), origin, static_cast<std::uint64_t>(w) * 4);
        }
        atlas.clear_color_dirty();
    }

    /// Upload a sub-rectangle of an existing atlas texture.
    void upload_region(const std::uint8_t* pixels, int atlas_width, const Rect& r) {
        using namespace mtl;
        if (device_ == nullptr || atlas_texture_ == nullptr || pixels == nullptr) return;
        content_changed_ = true;

        const int x = std::max(0, static_cast<int>(r.left()));
        const int y = std::max(0, static_cast<int>(r.top()));
        const int w = std::min(static_cast<int>(r.width()),  atlas_w_ - x);
        const int h = std::min(static_cast<int>(r.height()), atlas_h_ - y);
        if (w <= 0 || h <= 0) return;

        // The source is a row of the FULL atlas, so bytesPerRow is the atlas
        // width even though we upload a narrow slice — Metal strides through
        // the original buffer rather than needing a packed copy.
        const std::uint8_t* origin =
            pixels + static_cast<std::size_t>(y) * atlas_width + x;

        struct { std::uint64_t x, y, z, w, h, d; } region{
            static_cast<std::uint64_t>(x), static_cast<std::uint64_t>(y), 0,
            static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), 1};
        msg<void>(atlas_texture_, sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
                  region, static_cast<std::uint64_t>(0), origin,
                  static_cast<std::uint64_t>(atlas_width));
    }

    /// Render a draw list into an offscreen texture and read it back as
    /// RGBA8 — the same format `Framebuffer::to_rgba8` produces.
    ///
    /// This exists to make the GPU path FALSIFIABLE. "Metal costs 0.04 ms of
    /// CPU" is also exactly what a backend that draws nothing costs, and a
    /// benchmark cannot tell those apart. Rendering offscreen and diffing
    /// against the software rasteriser can: if the two agree pixel-for-pixel
    /// within antialiasing tolerance, the GPU is genuinely doing the work.
    ///
    /// It needs no window and no drawable, so CI can run it headless.
    [[nodiscard]] std::vector<std::uint8_t>
    render_offscreen(const DrawList& list, Color<Srgb> clear, int w, int h) {
        using namespace mtl;
        AutoreleasePool pool;
        if (device_ == nullptr || w <= 0 || h <= 0) return {};

        id desc = msg_cls<id>(objc_getClass("MTLTextureDescriptor"),
            sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
            pixel_format_bgra8_srgb,
            static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h),
            static_cast<BOOL>(NO));
        if (desc == nullptr) return {};
        msg<void>(desc, sel("setUsage:"), usage_render_target | usage_shader_read);
        // Managed/shared storage, so the CPU can read the result back.
        msg<void>(desc, sel("setStorageMode:"), static_cast<std::uint64_t>(0));

        id target = msg<id>(device_, sel("newTextureWithDescriptor:"), desc);
        if (target == nullptr) return {};

        // The viewport the vertex shader divides by must match this texture,
        // not the window — otherwise every position is scaled wrong.
        const Vec2 saved_vp = viewport_;
        const float saved_dpi = dpi_;
        viewport_ = Vec2{static_cast<float>(w), static_cast<float>(h)};
        dpi_ = 1.0f;

        encode_pass(target, list, clear, static_cast<float>(w), static_cast<float>(h),
                    /*present=*/nullptr, /*wait=*/true);

        viewport_ = saved_vp;
        dpi_ = saved_dpi;

        // Read back and swizzle BGRA -> RGBA.
        std::vector<std::uint8_t> bgra(static_cast<std::size_t>(w) * h * 4);
        struct { std::uint64_t x, y, z, w, h, d; } region{
            0, 0, 0, static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), 1};
        msg<void>(target, sel("getBytes:bytesPerRow:fromRegion:mipmapLevel:"),
                  bgra.data(), static_cast<std::uint64_t>(w) * 4, region,
                  static_cast<std::uint64_t>(0));
        msg<void>(target, sel("release"));

        std::vector<std::uint8_t> rgba(bgra.size());
        for (std::size_t i = 0; i < bgra.size(); i += 4) {
            rgba[i + 0] = bgra[i + 2];
            rgba[i + 1] = bgra[i + 1];
            rgba[i + 2] = bgra[i + 0];
            rgba[i + 3] = bgra[i + 3];
        }
        return rgba;
    }

    [[nodiscard]] std::uint32_t last_instances() const noexcept { return last_instances_; }
    [[nodiscard]] std::uint32_t last_draw_calls() const noexcept { return last_draw_calls_; }
    [[nodiscard]] std::string adapter_name() const {
        if (device_ == nullptr) return "none";
        id name = mtl::msg<id>(device_, mtl::sel("name"));
        const char* utf8 = mtl::msg<const char*>(name, mtl::sel("UTF8String"));
        return utf8 != nullptr ? utf8 : "Metal";
    }

  private:
    /// Clamp a batch's clip rect to a valid MTLScissorRect, or nothing when
    /// it lies entirely offscreen.
    ///
    /// Three separate hazards, all fatal rather than cosmetic: the draw
    /// list's default clip is an INFINITE rect (float -> uint64 conversion is
    /// undefined), a scroll container can push a clip whose origin is
    /// negative, and Metal terminates the process when a scissor exceeds the
    /// attachment. Clamping into the drawable handles all three.
    struct ScissorRect { std::uint64_t x, y, w, h; };

    [[nodiscard]] static std::optional<ScissorRect>
    clamp_scissor(const Rect& clip, float vw, float vh) {
        const float x0 = std::max(clip.left(),   0.0f);
        const float y0 = std::max(clip.top(),    0.0f);
        const float x1 = std::min(clip.right(),  vw);
        const float y1 = std::min(clip.bottom(), vh);
        if (!(x1 > x0) || !(y1 > y0)) return std::nullopt;

        return ScissorRect{static_cast<std::uint64_t>(x0),
                           static_cast<std::uint64_t>(y0),
                           static_cast<std::uint64_t>(x1 - x0),
                           static_cast<std::uint64_t>(y1 - y0)};
    }

    /// The glyph sampler.
    ///
    /// The fragment shader takes `sampler smp [[sampler(0)]]` and nothing was
    /// ever binding one — text would have sampled with undefined state.
    /// Linear filtering is what the software path's bilinear `Atlas::sample`
    /// does, and clamp-to-edge stops a glyph at the atlas border bleeding in
    /// its neighbour from the opposite side.
    [[nodiscard]] bool build_sampler() {
        using namespace mtl;
        id desc = msg<id>(msg_cls<id>(objc_getClass("MTLSamplerDescriptor"),
                                      sel("alloc")), sel("init"));
        if (desc == nullptr) return false;
        msg<void>(desc, sel("setMinFilter:"), filter_linear);
        msg<void>(desc, sel("setMagFilter:"), filter_linear);
        msg<void>(desc, sel("setSAddressMode:"), address_clamp_to_edge);
        msg<void>(desc, sel("setTAddressMode:"), address_clamp_to_edge);
        sampler_ = msg<id>(device_, sel("newSamplerStateWithDescriptor:"), desc);
        msg<void>(desc, sel("release"));
        return sampler_ != nullptr;
    }

    [[nodiscard]] static id create_system_default_device() {
        // MTLCreateSystemDefaultDevice is a C function, not a class method.
        using Fn = id (*)();
        auto* fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice"));
        return fn != nullptr ? fn() : nullptr;
    }

    /// Compile the shader and build the pipeline state.
    ///
    /// The MSL is assembled from `render/shader_source.hpp`, which holds the
    /// same kernel the CPU rasteriser runs. Sharing the source is what keeps
    /// GPU and software output identical rather than merely similar.
    [[nodiscard]] bool build_pipeline() {
        using namespace mtl;

        const std::string body = std::string{render::shaders::msl_kernel} +
                                 std::string{render::shaders::msl_shaders};

        // Framebuffer fetch ([[color(0)]]) lets glyphs blend exactly as
        // CoreGraphics does (encoded-space lerp). Apple-family GPUs have it;
        // anything else (or a compile failure) uses the coverage-reshaping
        // approximation. MAYAG_METAL_NO_FB_FETCH forces the latter so it can
        // be tested on Apple hardware.
        const bool apple_gpu = msg<BOOL>(device_, sel("supportsFamily:"), static_cast<std::int64_t>(1001)) != NO &&
                               std::getenv("MAYAG_METAL_NO_FB_FETCH") == nullptr;
        // (the iOS simulator compiles the first and refuses its pipeline)
        return (apple_gpu && build_pipeline("#define MG_FB_FETCH 1\n" + body)) || build_pipeline("#define MG_FB_FETCH 0\n" + body);
    }
    [[nodiscard]] bool build_pipeline(const std::string& source) {
        using namespace mtl;
        id err = nullptr;
        const auto refused = [&err](const char* what) {
            const char* why = err != nullptr ? msg<const char*>(msg<id>(err, sel("localizedDescription")), sel("UTF8String")) : nullptr;
            ::mayag::diag::say("metal: %s: %s\n", what, why != nullptr ? why : "no reason given");
            return false;
        };
        id library = msg<id>(device_, sel("newLibraryWithSource:options:error:"), nsstring(source), static_cast<id>(nullptr), &err);
        if (library == nullptr) return refused("shaders");

        id vfn = msg<id>(library, sel("newFunctionWithName:"), nsstring("mayag_vertex"));
        id ffn = msg<id>(library, sel("newFunctionWithName:"), nsstring("mayag_fragment"));
        if (vfn == nullptr || ffn == nullptr) return false;

        id desc = msg<id>(msg_cls<id>(objc_getClass("MTLRenderPipelineDescriptor"),
                                      sel("alloc")), sel("init"));
        const auto stage = [&](const char* set, const char* name) {   // (each is this descriptor's from here on)
            id fn = msg<id>(library, sel("newFunctionWithName:"), nsstring(name));
            msg<void>(desc, sel(set), fn);
            if (fn != nullptr) msg<void>(fn, sel("release"));
        };
        const auto make = [&] { return msg<id>(device_, sel("newRenderPipelineStateWithDescriptor:error:"), desc, &err); };
        msg<void>(desc, sel("setVertexFunction:"), vfn);
        msg<void>(desc, sel("setFragmentFunction:"), ffn);

        id attachments = msg<id>(desc, sel("colorAttachments"));
        id color0 = msg<id>(attachments, sel("objectAtIndexedSubscript:"),
                            static_cast<std::uint64_t>(0));
        msg<void>(color0, sel("setPixelFormat:"), pixel_format_bgra8_srgb);

        // Premultiplied source-over. The CPU already premultiplies every
        // instance colour, so the blend factors are (1, 1-srcA) and the GPU
        // does no per-pixel conversion at all.
        msg<void>(color0, sel("setBlendingEnabled:"), static_cast<BOOL>(YES));
        msg<void>(color0, sel("setSourceRGBBlendFactor:"), static_cast<std::uint64_t>(1));
        msg<void>(color0, sel("setSourceAlphaBlendFactor:"), static_cast<std::uint64_t>(1));
        msg<void>(color0, sel("setDestinationRGBBlendFactor:"), static_cast<std::uint64_t>(5));
        msg<void>(color0, sel("setDestinationAlphaBlendFactor:"), static_cast<std::uint64_t>(5));

        pipeline_ = make();
        if (pipeline_ == nullptr) return refused("pipeline");
        stage("setVertexFunction:", "mayag_rim_vertex");
        rim_pipeline_ = make();
        stage("setVertexFunction:", "mayag_fill_vertex");
        stage("setFragmentFunction:", "mayag_fill_fragment");
        fill_blend_pipeline_ = make();
        msg<void>(color0, sel("setBlendingEnabled:"), static_cast<BOOL>(NO));
        fill_pipeline_ = make();
        return (rim_pipeline_ != nullptr && fill_blend_pipeline_ != nullptr && fill_pipeline_ != nullptr) || refused("pipeline");
    }

    /// One draw call: `count` instances from `first` in this frame's buffer.
    ///
    /// Or one `hollow` box: its corners and edges by the program that knows
    /// every shape, the rest by one that knows a colour. A page is a few
    /// screens of plain boxes under its text, and an outline is as big as what
    /// it goes around: all of that through the first program was most of a
    /// frame (a phone's page of tiles: 2.6 ms on an M1, 13 on an A15).
    struct Hollow { Vec4 edge, deep; std::uint32_t which = 0; std::uint32_t pad_[3]{}; };   // (the shader's; which: the instance)
    struct Draw { std::uint32_t first, count, texture; ScissorRect cut; std::optional<Hollow> hollow{}; Vec4 color{}; };

    /// Where `in` is one colour (none, for an outline) in every pixel, if
    /// there is enough of that to be drawn by itself.
    [[nodiscard]] static std::optional<Hollow> hollow_of(const Instance& in, std::uint32_t which) noexcept {
        if (in.kind != kernel::KIND_ROUNDED_BOX || (in.flags & ~kernel::FLAG_STROKE) != 0u) return std::nullopt;
        if (in.rect.z < 32.0f || in.rect.w < 32.0f) return std::nullopt;   // (most are: a cell's ground)
        const auto within = [&in](float by) { return Vec4{std::ceil(in.rect.x + by), std::ceil(in.rect.y + by), std::floor(in.rect.x + in.rect.z - by), std::floor(in.rect.y + in.rect.w - by)}; };
        const float line = ((in.flags & kernel::FLAG_STROKE) != 0u ? in.params.x + 1.0f : 0.0f) + 1.0f;
        const float round = std::min(std::max({in.radii.x, in.radii.y, in.radii.z, in.radii.w}), std::min(in.rect.z, in.rect.w) * 0.5f) + 1.0f;
        const Hollow h{within(line), within(std::max(line, round)), which};
        const float w = h.deep.z - h.deep.x, t = h.deep.w - h.deep.y;
        if (w < 0.0f || t < 0.0f || std::max(w * (h.edge.w - h.edge.y), t * (h.edge.z - h.edge.x)) < 4096.0f) return std::nullopt;
        return h;
    }

    /// Write the frame's instances to this frame's buffer and work out its
    /// draw calls (draws_). When only part of the frame is redrawn, only what
    /// can reach that part goes over: a blinking cursor uploads, and runs the
    /// vertex shader for, the few instances around it, not a screen of text.
    void upload_draws(const DrawList& list, float vw, float vh, const Rect* region) {
        using namespace mtl;
        const std::size_t bytes = list.size() * sizeof(Instance);
        draws_.clear();
        last_uploaded_ = 0;

        // A RING of instance buffers, one per frame that may be in flight.
        //
        // With one buffer, the CPU's memcpy for frame N+1 overwrote the
        // instances the GPU was still reading for frame N whenever the CPU
        // ran ahead (mailbox presentation, no vsync wait: it does, by
        // design). Glyphs were drawn with the next frame's positions and
        // atlas uvs: text flickered, worst exactly when it was changing.
        // Now each frame writes its own buffer, and before reusing one the
        // CPU waits for the command buffer that last read it. With three
        // slots that wait almost never blocks.
        slot_ = (slot_ + 1) % ring_size;
        Slot& s = ring_[slot_];
        if (s.last_cmd != nullptr) {
            // MTLCommandBufferStatusCompleted = 4, Error = 5
            if (msg<std::uint64_t>(s.last_cmd, sel("status")) < 4) {
                const double w0 = gpu_timing() ? host_seconds() : 0.0;
                msg<void>(s.last_cmd, sel("waitUntilCompleted"));
                if (gpu_timing()) timing_.ring_wait += host_seconds() - w0;
            }
            if (gpu_timing())
                timing_.gpu += msg<double>(s.last_cmd, sel("GPUEndTime")) - msg<double>(s.last_cmd, sel("GPUStartTime")), ++timing_.gpu_n;
            msg<void>(s.last_cmd, sel("release"));
            s.last_cmd = nullptr;
        }
        // Grow geometrically, so a frame that adds one instance does not
        // reallocate. Unified memory means "upload" is just a memcpy.
        if (s.buffer == nullptr || bytes > s.capacity) {
            if (s.buffer != nullptr) msg<void>(s.buffer, sel("release"));
            s.capacity = num::max<std::size_t>(bytes * 2, 64 * 1024);
            s.buffer = msg<id>(device_, sel("newBufferWithLength:options:"),
                               static_cast<std::uint64_t>(s.capacity), storage_mode_shared);
        }
        instance_buffer_ = s.buffer;
        instance_capacity_ = s.capacity;
        if (instance_buffer_ == nullptr) return;

        auto* dst = static_cast<std::byte*>(msg<void*>(instance_buffer_, sel("contents")));
        if (dst == nullptr) return;
        const auto& insts = list.instances();
        const bool part = region != nullptr && (region->left() > 0.0f || region->top() > 0.0f ||
                                                region->right() < vw || region->bottom() < vh);
        if (!part) {
            std::memcpy(dst, insts.data(), bytes);
            last_uploaded_ = static_cast<std::uint32_t>(insts.size());
        }
        for (const Batch& batch : list.batches()) {
            if (batch.count == 0) continue;
            // Metal validates scissor rects against the drawable and aborts
            // the process on a violation, so clamping is a hard requirement
            // rather than defensive tidiness: the draw list's default clip is
            // an infinite rect, and an unbounded one resizes to garbage.
            const auto sc = clamp_scissor(batch.clip, vw, vh);
            if (!sc) continue;    // fully offscreen — nothing to draw
            ScissorRect cut = *sc;
            if (region != nullptr) {   // only the damage
                const auto x0 = std::max(cut.x, static_cast<std::uint64_t>(std::max(region->left(), 0.0f)));
                const auto y0 = std::max(cut.y, static_cast<std::uint64_t>(std::max(region->top(), 0.0f)));
                const auto x1 = std::min(cut.x + cut.w, static_cast<std::uint64_t>(std::min(region->right(), vw)));
                const auto y1 = std::min(cut.y + cut.h, static_cast<std::uint64_t>(std::min(region->bottom(), vh)));
                if (x1 <= x0 || y1 <= y0) continue;
                cut = ScissorRect{x0, y0, x1 - x0, y1 - y0};
            }
            std::uint32_t first = batch.first, count = batch.count;
            if (part) {
                const float l = static_cast<float>(cut.x), t = static_cast<float>(cut.y);
                const float r = static_cast<float>(cut.x + cut.w), b = static_cast<float>(cut.y + cut.h);
                first = last_uploaded_;
                for (std::uint32_t k = batch.first; k < batch.first + batch.count; ++k) {
                    const Instance& in = insts[k];
                    // the quad the vertex shader makes of it, and a pixel for rounding
                    const float pad = kernel::quad_pad(in.kind, in.flags, in.params.x) + 1.0f;
                    if (in.rect.x - pad >= r || in.rect.x + in.rect.z + pad <= l ||
                        in.rect.y - pad >= b || in.rect.y + in.rect.w + pad <= t) continue;
                    std::memcpy(dst + static_cast<std::size_t>(last_uploaded_) * sizeof(Instance), &in, sizeof(Instance));
                    ++last_uploaded_;
                }
                count = last_uploaded_ - first;
                if (count == 0) continue;
            }
            const auto put = [&](std::uint32_t from, std::uint32_t n) {
                if (n == 0) return;
                // The same scissor and texture as the call before, and next to it
                // in the buffer: one call (instances draw in order either way).
                if (!draws_.empty()) {
                    Draw& d = draws_.back();
                    if (!d.hollow && d.texture == batch.texture && d.first + d.count == from && d.cut.x == cut.x && d.cut.y == cut.y &&
                        d.cut.w == cut.w && d.cut.h == cut.h) { d.count += n; return; }
                }
                draws_.push_back(Draw{from, n, batch.texture, cut});
            };
            const auto* at = part ? reinterpret_cast<const Instance*>(dst) + first : insts.data() + first;
            std::uint32_t done = 0;
            for (std::uint32_t k = 0; k < count; ++k)
                if (const auto h = hollow_of(at[k], first + k)) {
                    put(first + done, k - done);
                    draws_.push_back(Draw{first + k, 1, batch.texture, cut, h, (at[k].flags & kernel::FLAG_STROKE) != 0u ? Vec4{} : at[k].color});
                    done = k + 1;
                }
            put(first + done, count - done);
        }
    }

    /// Remember which command buffer reads the current ring slot.
    void retire_slot(id cmd) {
        using namespace mtl;
        ring_[slot_].last_cmd = msg<id>(cmd, sel("retain"));
    }

    static constexpr std::size_t ring_size = 3;
    struct Slot { id buffer = nullptr; std::size_t capacity = 0; id last_cmd = nullptr; };
    std::array<Slot, ring_size> ring_{};
    std::size_t slot_ = 0;

  public:
    /// Frames that reached the display (or were replaced) since the last call.
    [[nodiscard]] std::vector<Presented> take_presented() {
        return sink_ != nullptr ? sink_->take() : std::vector<Presented>{};
    }

    [[nodiscard]] bool fifo() const noexcept { return fifo_; }

    /// The CAMetalLayer frames go to (the view's, or a sublayer of it).
    [[nodiscard]] id layer() const noexcept { return layer_; }
    /// Present with per-pixel alpha (a translucent window): the layer stops
    /// claiming every pixel, so Core Animation blends it over what is behind,
    /// and the clear keeps the background's alpha. Opaque is the fast path
    /// (no blend in WindowServer's composite; direct scanout when fullscreen).
    void set_transparent(bool on) {
        transparent_ = on;
        if (layer_ != nullptr) mtl::msg<void>(layer_, mtl::sel("setOpaque:"), static_cast<BOOL>(on ? NO : YES));
    }
    [[nodiscard]] bool transparent() const noexcept { return transparent_; }

  private:
    struct ClearValue { double r, g, b, a; };
    /// The pass's clear, in LINEAR light because the target is sRGB-encoded on
    /// write (passing the sRGB value would double-encode the background).
    /// Premultiplied the way Core Animation (and anyone reading the pixels
    /// back) reads them -- the ENCODED colour scaled by alpha -- so the paper
    /// shows exactly the scheme's colour at window.opacity, not a brighter
    /// one. An opaque layer ignores the alpha; an offscreen shot keeps it.
    [[nodiscard]] static ClearValue clear_value(Color<Srgb> clear) noexcept {
        const float a = std::clamp(clear.a, 0.0f, 1.0f);
        const auto lin = Color<Srgb>{clear.c0 * a, clear.c1 * a, clear.c2 * a, 1.0f}.to<Linear>();
        return {static_cast<double>(lin.c0), static_cast<double>(lin.c1), static_cast<double>(lin.c2), static_cast<double>(a)};
    }
    bool transparent_ = false;

  public:
    /// Instances the last frame wrote to the GPU's buffer (of last_instances_).
    [[nodiscard]] std::uint32_t last_uploaded() const noexcept { return last_uploaded_; }
    /// Was the last frame's damage found from the one before (`prev`)?
    [[nodiscard]] bool last_stepped() const noexcept { return last_stepped_; }
    /// Did the last render_offscreen_damaged leave the canvas out?
    [[nodiscard]] bool last_direct() const noexcept { return last_direct_; }
    /// Did it hash every tile of the frame?
    [[nodiscard]] bool last_hashed() const noexcept { return last_hashed_; }

  private:
    /// The layer's next drawable, or null: the display has none to give.
    /// MAYAG_METAL_REFUSE=N: every Nth is refused, to see that no frame is lost.
    [[nodiscard]] id next_drawable() {
        static const int refuse = [] { const char* e = std::getenv("MAYAG_METAL_REFUSE"); return e != nullptr ? std::atoi(e) : 0; }();
        returned_before_ = sink_ != nullptr ? sink_->returned() : 0;
        if (refuse > 0 && ++asked_ % refuse == 0) {
            ::mayag::diag::say("metal: drawable refused (MAYAG_METAL_REFUSE)\n");
            returned_before_ = ~std::uint64_t{0};   // none is really out: ask again as if one came back
            refused_at_ = host_seconds();
            return nullptr;
        }
        if (refused_at_ > 0.0)
            ::mayag::diag::say("metal: owed frame drawn %.1f ms after its refusal\n", (host_seconds() - std::exchange(refused_at_, 0.0)) * 1e3);
        return mtl::msg<id>(layer_, mtl::sel("nextDrawable"));
    }
    std::uint64_t returned_before_ = 0;   ///< PresentSink::returned() when a drawable was last asked for
    int           asked_ = 0;             ///< MAYAG_METAL_REFUSE's count
    double        refused_at_ = 0.0;      ///< ...and when it last refused, until a frame is drawn

    /// False: no drawable, nothing presented.
    [[nodiscard]] bool present_empty(Color<Srgb> clear, FrameTag tag = {}) {
        using namespace mtl;
        id drawable = next_drawable();
        if (drawable == nullptr) return false;
        track(drawable, tag);

        id desc = msg_cls<id>(objc_getClass("MTLRenderPassDescriptor"), sel("renderPassDescriptor"));
        id color0 = msg<id>(msg<id>(desc, sel("colorAttachments")),
                            sel("objectAtIndexedSubscript:"), static_cast<std::uint64_t>(0));
        msg<void>(color0, sel("setTexture:"), msg<id>(drawable, sel("texture")));
        msg<void>(color0, sel("setLoadAction:"), load_action_clear);
        msg<void>(color0, sel("setStoreAction:"), store_action_store);

        const auto c = clear_value(clear);
        msg<void>(color0, sel("setClearColor:"), c);

        id cmd = msg<id>(queue_, sel("commandBuffer"));
        id enc = msg<id>(cmd, sel("renderCommandEncoderWithDescriptor:"), desc);
        msg<void>(enc, sel("endEncoding"));
        msg<void>(cmd, sel("presentDrawable:"), drawable);
        content_changed_ = false;
        msg<void>(cmd, sel("commit"));
        flush_core_animation();
        return true;
    }

    /// Hand the presented drawable to the window server now. Core Animation
    /// commits layer changes from an AppKit run-loop observer; a program on
    /// its own loop (jaal's kqueue) only spins AppKit when it polls for
    /// input, so without this a frame drawn while idle (a remote window
    /// updating by itself) stayed off screen until the next key or mouse
    /// move.
    static void flush_core_animation() {
        static const bool off = std::getenv("MAYAG_NO_CA_FLUSH") != nullptr;
        if (off) return;
        mtl::msg_cls<void>(objc_getClass("CATransaction"), mtl::sel("flush"));
    }

    id    device_ = nullptr;
    id    queue_ = nullptr;
    id    layer_ = nullptr;
    id    pipeline_ = nullptr;
    id    rim_pipeline_ = nullptr;                              ///< pipeline_, around a hole
    id    fill_pipeline_ = nullptr, fill_blend_pipeline_ = nullptr;   ///< one colour, written as is, or over what is there
    // ── damage (submit): the canvas keeps last frame's pixels, re-shaded where tiles changed ──
    id    canvas_ = nullptr;
    int   canvas_w_ = 0, canvas_h_ = 0;
    bool  canvas_ok_ = false;                    ///< the screen shows the frame keys_ describe, and canvas_ holds it...
    bool  canvas_behind_ = false;                ///< ...or not: the last frames went straight to the drawable
    bool  last_direct_ = false;
    int   much_ = 0;                             ///< frames in a row that changed most of the screen
    /// Draw this frame past the canvas? Of a dear one, not the first that
    /// changed much: one now and then among small changes is cheaper kept.
    [[nodiscard]] bool goes_direct(const DrawList& list, const Rect& region, int w, int h) noexcept {
        much_ = region.size.x * region.size.y >= 0.6f * static_cast<float>(w) * static_cast<float>(h) ? much_ + 1 : 0;
        return canvas_ok_ && canvas_ != nullptr && canvas_w_ == w && canvas_h_ == h && (much_ > 2 || is_light(list, w, h));
    }
    /// All of the frame costs the GPU less than the canvas does by itself (it
    /// is loaded, kept and copied, however little of it changed): under a third
    /// of a screen for the program that knows every shape, the rest one colour.
    /// A terminal of text is: 0.32 ms on an M1 at 1170x2532, for 0.63.
    [[nodiscard]] static bool is_light(const DrawList& list, int w, int h) noexcept {
        const float most = 0.35f * static_cast<float>(w) * static_cast<float>(h);
        float area = 0.0f;
        const auto& all = list.instances();
        for (const Batch& batch : list.batches()) {
            const Rect seen = batch.clip.intersect(Rect{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)});
            for (std::uint32_t k = batch.first; k < batch.first + batch.count; ++k) {
                if (hollow_of(all[k], 0)) continue;
                const Vec4& r = all[k].rect;
                const float pad = kernel::quad_pad(all[k].kind, all[k].flags, all[k].params.x);
                const Rect in = seen.intersect(Rect{r.x - pad, r.y - pad, r.z + 2.0f * pad, r.w + 2.0f * pad});
                if ((area += std::max(in.size.x, 0.0f) * std::max(in.size.y, 0.0f)) > most) return false;
            }
        }
        return true;
    }
    std::vector<std::uint64_t> keys_, next_keys_;
    Tiled::DamageScratch       damage_scratch_;
    /// What a key depends on besides the list: keys can be stepped from one
    /// frame to the next only while all of it holds.
    struct KeyBasis {
        Color<Srgb> clear{}; std::uint64_t atlas = 0, textures = 0;
        friend bool operator==(const KeyBasis&, const KeyBasis&) = default;
    } basis_{}, next_basis_{};
    void accept_keys() { keys_.swap(next_keys_); keys_fresh_ = next_fresh_; basis_ = next_basis_; }
    bool          keys_fresh_ = false, next_fresh_ = false;   ///< keys_ are the canvas's frame's (not left stale by a scroll)
    int           hash_wait_ = 1, hash_pause_ = 0;            ///< frames of much change between hashes: the backoff, and what is left of it
    int           calm_ = 0;                                  ///< frames of small change since the keys went stale
    bool          last_stepped_ = false, last_hashed_ = false;
    std::uint64_t atlas_epoch_ = 1;              ///< bumped when glyphs already drawn may change (atlas realloc)
    std::uint64_t tex_serial_ = 0;               ///< bumped with any tex_version_
    std::unordered_map<std::uint32_t, std::uint64_t> tex_version_;   ///< image id -> its pixels' version
    void touch_texture(std::uint32_t key) { ++tex_version_[key]; ++tex_serial_; }
    /// A canvas w x h in the drawable's format; a new one holds nothing yet.
    [[nodiscard]] bool ensure_canvas(int w, int h) {
        using namespace mtl;
        if (canvas_ != nullptr && canvas_w_ == w && canvas_h_ == h) return true;
        if (canvas_ != nullptr) msg<void>(canvas_, sel("release"));
        canvas_ = nullptr;
        canvas_ok_ = false;
        id desc = msg_cls<id>(objc_getClass("MTLTextureDescriptor"),
                              sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
                              pixel_format_bgra8_srgb, static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), static_cast<BOOL>(NO));
        if (desc == nullptr) return false;
        msg<void>(desc, sel("setUsage:"), usage_render_target | usage_shader_read);
        msg<void>(desc, sel("setStorageMode:"), static_cast<std::uint64_t>(2));   // private: the GPU's alone
        canvas_ = msg<id>(device_, sel("newTextureWithDescriptor:"), desc);
        canvas_w_ = w;
        canvas_h_ = h;
        return canvas_ != nullptr;
    }
    id    sampler_ = nullptr;
    id    instance_buffer_ = nullptr;
    id    atlas_texture_ = nullptr;
    id    color_texture_ = nullptr;
    int   color_w_ = 0, color_h_ = 0;

    std::size_t   instance_capacity_ = 0;
    int           atlas_w_ = 0, atlas_h_ = 0;
    struct Image {
        id  texture = nullptr;
        int w = 0, h = 0;
    };
    std::map<std::uint32_t, Image> images_;  // image(id) textures
    id            scratch_ = nullptr;          // move_image_rows' staging texture
    int           scratch_w_ = 0, scratch_h_ = 0;
    std::uint32_t atlas_generation_ = 0;
    bool          atlas_uploaded_ = false;
    Vec2          viewport_{};
    float         dpi_ = 1.0f;
    bool          valid_ = false;
    bool          fifo_ = false;
    bool          content_changed_ = true;   ///< pixels changed since the last present (see needs_present)
    std::uint32_t last_instances_ = 0;
    std::uint32_t last_draw_calls_ = 0;
    std::uint32_t last_uploaded_ = 0;
    std::vector<Draw> draws_;        ///< this frame's draw calls (upload_draws)
    PresentSink*  sink_ = nullptr;   // immortal; copies of the device share it

    /// Ask to be told when this drawable reaches the display. Must happen
    /// before presentDrawable:/commit.
    void track(id drawable, FrameTag tag) {
        if (sink_ == nullptr) return;
        if (!mtl::msg<BOOL>(drawable, mtl::sel("respondsToSelector:"), mtl::sel("addPresentedHandler:"))) { sink_ = nullptr; return; }   // (the iOS simulator's never tell)
        const auto did = mtl::msg<unsigned long>(drawable, mtl::sel("drawableID"));
        sink_->begin(did, tag, host_seconds());
        mtl::msg<void>(drawable, mtl::sel("addPresentedHandler:"), sink_->block());
    }
};

}  // namespace mayag::backend
