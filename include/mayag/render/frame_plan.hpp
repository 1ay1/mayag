#pragma once
// mayag::render::FramePlanner — the order a GPU draws one DrawList in, when
// glyphs and shapes blend differently.
//
// WHY
// ---
// Shapes composite in LINEAR light (an _SRGB colour target). Text does not:
// CoreGraphics, and therefore every mac app and mayag's software reference,
// draws a glyph as a lerp of sRGB-ENCODED values (kernel::encoded_text_source).
// A fragment shader cannot see the destination, so a GPU gets that exact
// blend only by rendering glyphs through a UNORM view of the same image —
// a different render pass. The planner decides which instances go in which
// pass so the frame still looks exactly as if drawn in list order.
//
// HOW
// ---
// Every instance gets a LAYER: even layers draw shapes, odd layers draw text.
// An instance must land above every EARLIER instance it overlaps — on the
// same layer if it is the same class (a layer keeps list order), on a later
// one otherwise — and instances that don't overlap commute freely. So a
// whole screen of labels on their cards needs 2 passes, not one per label:
// layer 0 every card, layer 1 every label. Overlap is tested on exact,
// conservative pixel bounds (the quad's antialiasing skirt, a shadow's blur,
// the batch clip) through a coarse tile grid, so the cost is linear in the
// instances for real UIs.
//
// A backdrop (frosted glass) reads everything drawn before it, so it splits
// the frame into segments planned independently, with a capture between.
//
// Pure C++, no GPU: tests/test_vulkan.cpp checks it headless.

#include "draw_list.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace mayag::render {

/// One CmdDraw: `count` consecutive instances from `first`, under the clip
/// of batch `batch`.
struct DrawRun {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t batch = 0;
    /// What it draws is all in here (one that says nothing: anywhere).
    float x0 = 0, y0 = 0, x1 = 1e9f, y1 = 1e9f;
    /// It bit by bit (FramePlan::pieces), for who draws only some places of
    /// the target: a screen of text is one run, and each line of it is not
    /// everywhere. None: it is not known by less than all of it.
    std::uint32_t pieces_begin = 0, pieces_end = 0;
};

/// The next `count` instances of a run, and what holds what they draw.
struct RunPiece { std::uint32_t count = 0; float x0 = 0, y0 = 0, x1 = 0, y1 = 0; };

/// One step of the frame: a pass of shapes, a pass of text (drawn through
/// the encoded view), or a backdrop capture of the region `capture_instance`
/// reads.
struct PassStep {
    enum class Kind : std::uint8_t { shapes, text, capture };
    Kind          kind = Kind::shapes;
    std::uint32_t runs_begin = 0, runs_end = 0;
    std::uint32_t capture_instance = 0;
};

struct FramePlan {
    std::vector<PassStep> steps;
    std::vector<DrawRun>  runs;
    std::vector<RunPiece> pieces;
    /// Some text ran out of layers (FramePlanner::max_text_layer) and is
    /// drawn with the shapes, in their blend. WHICH text depends on how the
    /// list is grouped, not only on what is in it: the same instances as
    /// one recording's lines or as loose glyphs can come out a shade apart
    /// at their edges. Two such frames are then not told apart by their
    /// lists (render::damage) -- whoever presents boxes presents all of a
    /// frame planned anew with this set, or after one that had it.
    bool fell_back = false;
    void clear() { steps.clear(); runs.clear(); pieces.clear(); fell_back = false; }
    [[nodiscard]] std::size_t passes() const noexcept {
        std::size_t n = 0;
        for (const auto& s : steps) n += s.kind != PassStep::Kind::capture;
        return n;
    }
};

class FramePlanner {
  public:
    /// Highest layer a glyph may take. Past it a glyph draws with the shapes
    /// (the coverage-reshaping approximation): a pathological frame of text
    /// stacked over shapes over text costs at most ~this many passes.
    static constexpr std::uint16_t max_text_layer = 15;

    /// Plan `dl` for a `vw` x `vh` target. `encoded_text` false: no text
    /// passes at all (the device has no UNORM view), which is exactly the
    /// list's own batches in order.
    const FramePlan& plan(const DrawList& dl, std::uint32_t vw, std::uint32_t vh, bool encoded_text) {
        const auto& insts = dl.instances();
        const auto& batches = dl.batches();
        const std::size_t n = insts.size();
        // A plan is made of what is placed and nothing else: each group's or
        // lone instance's box and class, in list order, and the batches. A
        // frame that places what the last one placed -- a spinner's turn, a
        // blink, a colour that changed -- is planned as that one was, and
        // saying so is a walk of the list's groups, not their placing: a
        // tenth of a frame in which one cell changed.
        sign(dl, vw, vh, encoded_text);
        if (signed_ && sig_next_ == sig_) { stats = {}; return plan_; }
        sig_.swap(sig_next_);
        signed_ = true;
        stats = {};
        stats.planned = true;
        plan_.clear();
        if (n == 0 || batches.empty()) return plan_;

        seg_batch_ = 0;

        // Segments split at each backdrop batch (a backdrop never merges, so
        // its batch is that one instance).
        std::uint32_t seg_begin = 0;
        for (std::uint32_t b = 0; b < batches.size(); ++b) {
            const Batch& bt = batches[b];
            if (bt.count == 0 || !dl.backdrop_at(bt.first)) continue;
            plan_segment(dl, seg_begin, bt.first, vw, vh, encoded_text);
            PassStep cap;
            cap.kind = PassStep::Kind::capture;
            cap.capture_instance = bt.first;
            plan_.steps.push_back(cap);
            seg_begin = bt.first;   // the backdrop itself opens the next segment
        }
        plan_segment(dl, seg_begin, static_cast<std::uint32_t>(n), vw, vh, encoded_text);
        return plan_;
    }

  private:
    static constexpr std::uint32_t no_batch = 0xFFFFFFFFu;
    static constexpr int tile = 32;

  public:
    /// What the last plan() cost (MAYAG_GPU_TRACE): groups and lone
    /// instances placed, wide boxes and tile entries compared with them.
    struct Stats { bool planned = false; std::uint32_t items = 0, wide_read = 0, tile_read = 0, tiles = 0; } stats;
    /// The plan the last plan() returned.
    [[nodiscard]] const FramePlan& last() const noexcept { return plan_; }

  private:
    struct Box { float x0 = 0, y0 = 0, x1 = 0, y1 = 0; };
    /// What holds both (one with nothing in it adds nothing).
    [[nodiscard]] static Box both(const Box& a, const Box& b) noexcept {
        if (a.x1 <= a.x0 || a.y1 <= a.y0) return b;
        if (b.x1 <= b.x0 || b.y1 <= b.y0) return a;
        return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
    }

    /// Everything plan() reads of a list, into sig_next_: the target, the
    /// batches, and what is placed as one (plan_segment's own rule: a group
    /// the list knows of, whole in one batch, or a lone instance) with its
    /// box and class.
    void sign(const DrawList& dl, std::uint32_t vw, std::uint32_t vh, bool encoded_text) {
        const auto& insts = dl.instances();
        const auto& batches = dl.batches();
        const auto& groups = dl.groups();
        const auto n = static_cast<std::uint32_t>(insts.size());
        auto& s = sig_next_;
        s.clear();
        const auto bits = [](float v) { std::uint32_t u; std::memcpy(&u, &v, sizeof u); return u; };
        s.insert(s.end(), {vw, vh, encoded_text ? 1u : 0u, n, static_cast<std::uint32_t>(batches.size())});
        for (const Batch& b : batches)
            s.insert(s.end(), {b.first, b.count, static_cast<std::uint32_t>(b.blend), bits(b.clip.origin.x), bits(b.clip.origin.y), bits(b.clip.size.x), bits(b.clip.size.y)});
        auto g = groups.begin();
        std::uint32_t at = 0;
        DrawList::Reader read{dl};
        for (std::uint32_t i = 0; i < n;) {
            while (at < batches.size() && batches[at].first + batches[at].count <= i) ++at;
            if (at == batches.size() || batches[at].first > i) { ++i; continue; }   // in no batch: never drawn (the batches say which)
            const Batch& bt = batches[at];
            while (g != groups.end() && g->first < i) ++g;
            const bool grouped = g != groups.end() && g->first == i && g->count != 0 && g->count <= n - i &&
                                 i + g->count <= bt.first + bt.count && !(g->text && bt.blend != BlendMode::normal);
            if (grouped) {
                const Box r = clipped(Box{g->x0, g->y0, g->x1, g->y1}, bt, vw, vh);
                s.insert(s.end(), {i, g->count, g->text ? 5u : 4u, bits(r.x0), bits(r.y0), bits(r.x1), bits(r.y1)});
                i += g->count;
                continue;
            }
            const Instance& in = read.at(i);
            const Box r = bounds(in, bt, vw, vh);
            const std::uint32_t kind = (is_text(in, bt) ? 1u : 0u) | (static_cast<ShapeKind>(in.kind) == ShapeKind::backdrop ? 2u : 0u);
            s.insert(s.end(), {i, 1u, kind, bits(r.x0), bits(r.y0), bits(r.x1), bits(r.y1)});
            ++i;
        }
    }

    /// Pixels an instance can leave ink on, conservatively: its rect and
    /// what of its skirt can hold coverage (ink_pad: an antialiased edge's
    /// ramp, a drop shadow's blur reach; nothing for a glyph or a rectangle
    /// on whole pixels), intersected with its batch clip and the target.
    [[nodiscard]] static Box bounds(const Instance& in, const Batch& b, std::uint32_t vw, std::uint32_t vh) noexcept {
        const auto kind = static_cast<ShapeKind>(in.kind);
        float pad = ink_pad(in);
        if (kind == ShapeKind::backdrop) pad = kernel::backdrop_reach(in.params.x);
        return clipped(Box{in.rect.x - pad, in.rect.y - pad, in.rect.x + in.rect.z + pad, in.rect.y + in.rect.w + pad}, b, vw, vh);
    }
    [[nodiscard]] static Box clipped(Box r, const Batch& b, std::uint32_t vw, std::uint32_t vh) noexcept {
        const Rect& c = b.clip;
        if (c.size.x < 1e8f && c.size.y < 1e8f && c.size.x > 0.0f && c.size.y > 0.0f) {
            r.x0 = std::max(r.x0, c.left());  r.y0 = std::max(r.y0, c.top());
            r.x1 = std::min(r.x1, c.right()); r.y1 = std::min(r.y1, c.bottom());
        }
        r.x0 = std::max(r.x0, 0.0f); r.y0 = std::max(r.y0, 0.0f);
        r.x1 = std::min(r.x1, static_cast<float>(vw)); r.y1 = std::min(r.y1, static_cast<float>(vh));
        return r;
    }

    [[nodiscard]] static bool is_text(const Instance& in, const Batch& b) noexcept {
        return static_cast<ShapeKind>(in.kind) == ShapeKind::glyph && b.blend == BlendMode::normal &&
               (in.flags & instance_flags::gradient) == 0;
    }

    void plan_segment(const DrawList& dl, std::uint32_t begin, std::uint32_t end,
                      std::uint32_t vw, std::uint32_t vh, bool encoded_text) {
        if (begin >= end) return;
        const auto& insts = dl.instances();
        const auto& batches = dl.batches();
        // (a span that is away has its instances with its recording)
        DrawList::Reader read{dl};
        const auto inst = [&](std::uint32_t i) -> const Instance& { return read.at(i); };

        // Instances are asked about in list order, and so are their batches:
        // the one an instance is in is the one the search stands at, or none.
        const auto batch_of = [&](std::uint32_t i, std::uint32_t& at) {
            while (at < batches.size() && batches[at].first + batches[at].count <= i) ++at;
            return at < batches.size() && batches[at].first <= i ? at : no_batch;
        };
        (void)batch_of(begin, seg_batch_);
        // A group the list knows of (DrawList::Group: a line of glyphs, a row
        // of shapes) starting at `i`, whole inside this segment and batch `b`.
        const auto& groups = dl.groups();
        const auto first_group = std::lower_bound(groups.begin(), groups.end(), begin,
                                                  [](const DrawList::Group& g, std::uint32_t at) { return g.first < at; });
        const auto group_at = [&](auto& g, std::uint32_t i, std::uint32_t b) -> const DrawList::Group* {
            while (g != groups.end() && g->first < i) ++g;
            if (g == groups.end() || g->first != i || g->count == 0 || g->count > end - i) return nullptr;
            return i + g->count <= batches[b].first + batches[b].count ? &*g : nullptr;
        };
        const auto close_step = [&](PassStep::Kind kind, std::uint32_t runs_begin) {
            const auto runs_end = static_cast<std::uint32_t>(plan_.runs.size());
            if (runs_end == runs_begin) return;
            if (!plan_.steps.empty() && plan_.steps.back().kind == kind && plan_.steps.back().runs_end == runs_begin) {
                plan_.steps.back().runs_end = runs_end;
            } else {
                PassStep s;
                s.kind = kind; s.runs_begin = runs_begin; s.runs_end = runs_end;
                plan_.steps.push_back(s);
            }
        };

        // Nothing here reads every instance: a group says what it is, and a
        // screen of text or a strip of bars is groups. (Reading 40k instances
        // of 128 bytes to learn each one's kind was most of planning a frame
        // whose plan is: the shapes, then the text.)
        bool any_text = false;
        if (encoded_text) {
            auto g = first_group;
            std::uint32_t at = seg_batch_;
            for (std::uint32_t i = begin; i < end && !any_text;) {
                const std::uint32_t b = batch_of(i, at);
                if (b == no_batch) { ++i; continue; }
                if (const DrawList::Group* grp = group_at(g, i, b)) {
                    any_text = grp->text && batches[b].blend == BlendMode::normal;   // under another blend its glyphs draw as shapes
                    i += grp->count;
                    continue;
                }
                any_text = is_text(inst(i), batches[b]);
                ++i;
            }
        }

        if (!any_text) {   // one layer: the list's own batches, in order
            const auto runs_begin = static_cast<std::uint32_t>(plan_.runs.size());
            for (std::uint32_t b = seg_batch_; b < batches.size() && batches[b].first < end; ++b) {
                const std::uint32_t lo = std::max(batches[b].first, begin);
                const std::uint32_t hi = std::min({batches[b].first + batches[b].count, end, static_cast<std::uint32_t>(insts.size())});
                if (hi > lo) plan_.runs.push_back(DrawRun{lo, hi - lo, b});
            }
            close_step(PassStep::Kind::shapes, runs_begin);
            return;
        }

        std::uint16_t top = 0;
        pieces_.clear();
        {
            gw_ = static_cast<int>((vw + tile - 1) / tile);
            gh_ = static_cast<int>((vh + tile - 1) / tile);
            if (grid_.size() < static_cast<std::size_t>(gw_) * gh_) grid_.resize(static_cast<std::size_t>(gw_) * gh_);
            if (bands_.size() < static_cast<std::size_t>(gh_)) bands_.resize(static_cast<std::size_t>(gh_));
            entries_.clear();
            // A tile or a band is this segment's when it carries its stamp:
            // no pass over them to empty them, before or after.
            links_.clear();
            if (++stamp_ == 0) {
                for (Cell& c : grid_) c = Cell{};
                for (Band& b : bands_) b = Band{};
                stamp_ = 1;
            }
            const Cell none{};
            const Band no_band{};
            const auto raise = [](int need, int layer, bool as_text) {
                return std::max(need, layer + ((((layer & 1) != 0) == as_text) ? 0 : 1));
            };
            // The largest shape nothing has yet been placed above: another shape
            // wholly inside it goes on its layer, and stands for nothing it
            // doesn't already stand for. A chart's or a picture's thousands of
            // shapes on their card never touch the grid.
            Box pane{};
            float pane_area = 0;
            std::uint16_t pane_layer = 0;
            // A group is placed as one: its box holds every member's, so
            // whatever must be above or below one of them is above or below
            // them all, and among themselves they keep list order on one
            // layer. A screen of text is then its lines and a minimap one
            // strip, not tens of thousands of instances: reading and placing
            // each was a quarter of a terminal's frame.
            auto g = first_group;
            std::uint32_t at = seg_batch_;
            std::uint32_t count = 1;
            for (std::uint32_t i = begin; i < end; i += count) {
                count = 1;
                const std::uint32_t b = batch_of(i, at);
                if (b == no_batch) continue;
                const Batch& bt = batches[b];
                const DrawList::Group* grp = group_at(g, i, b);
                if (grp != nullptr && grp->text && bt.blend != BlendMode::normal) grp = nullptr;   // glyphs that draw as shapes: one by one
                if (grp != nullptr) count = grp->count;
                const Instance* one = grp != nullptr ? nullptr : &inst(i);
                const Box r = grp != nullptr ? clipped(Box{grp->x0, grp->y0, grp->x1, grp->y1}, bt, vw, vh) : bounds(*one, bt, vw, vh);
                const bool text = grp != nullptr ? grp->text : is_text(*one, bt);
                // what was placed, in list order: neighbours on one layer of one batch are one piece
                const auto put = [&](std::uint16_t l) {
                    if (!pieces_.empty()) {
                        Piece& p = pieces_.back();
                        if (p.layer == l && p.batch == b && p.first + p.count == i && p.count < piece_from) { p.count += count; p.in = both(p.in, r); return; }
                    }
                    pieces_.push_back(Piece{i, count, b, l, r});
                };
                if (r.x1 <= r.x0 || r.y1 <= r.y0) { put(text ? 1 : 0); continue; }
                if (!text && pane_area > 0 && r.x0 >= pane.x0 && r.y0 >= pane.y0 && r.x1 <= pane.x1 && r.y1 <= pane.y1) {
                    put(pane_layer);
                    continue;
                }
                const int tx0 = static_cast<int>(r.x0) / tile, ty0 = static_cast<int>(r.y0) / tile;
                const int tx1 = std::min(gw_ - 1, static_cast<int>(r.x1) / tile);
                const int ty1 = std::min(gh_ - 1, static_cast<int>(r.y1) / tile);

                // Lowest layer above everything earlier it overlaps. An
                // entry's class is its layer's parity, so "same class: its
                // layer, other class: one above" always has i's parity.
                //
                // A tile's highest layer of each class bounds what anything in
                // it can ask for, so a tile that cannot raise `need` is not
                // scanned, and a scan stops once it reached the bound. In a
                // screen of text that is nearly every glyph (its card is on 0,
                // it is on 1): comparing each with all the glyphs around it was
                // a quarter of a terminal's whole frame.
                //
                // And what covers a whole tile is above all that was there, so
                // it alone counts from then on: the tile's floor. Thousands of
                // small shapes on one card don't each search for the card.
                //
                // A WIDE box (a line of text, a pane, the window's paper) is
                // not kept in each of the tiles it crosses but once in each
                // band -- a row of tiles -- it reaches, and a band knows the
                // highest layer of each class among its wide boxes and among
                // all its tiles hold: a line of text asks its two bands, not
                // its ninety tiles (see Band).
                const auto place = [&](bool as_text) {
                    int need = as_text ? 1 : 0;
                    for (int ty = ty0; ty <= ty1; ++ty) {
                        const Band& mine = bands_[static_cast<std::size_t>(ty)];
                        const Band& band = mine.stamp == stamp_ ? mine : no_band;
                        if (band.floor >= 0 && r.y1 > static_cast<float>(ty * tile)) need = raise(need, band.floor, as_text);
                        const int wide_bound = as_text ? std::max(band.top_text, band.top_shape + 1) : std::max(band.top_shape, band.top_text + 1);
                        for (std::uint32_t k = band.head; k != no_link && need < wide_bound; k = links_[k].next) {
                            const Entry& en = entries_[links_[k].id];
                            ++stats.wide_read;
                            if (en.b.x0 >= r.x1 || en.b.x1 <= r.x0 || en.b.y0 >= r.y1 || en.b.y1 <= r.y0) continue;
                            need = raise(need, en.layer, as_text);
                        }
                        // nothing its tiles hold can ask for more: none of them is read
                        if (need >= (as_text ? std::max(band.tile_text, band.tile_shape + 1) : std::max(band.tile_shape, band.tile_text + 1))) continue;
                        for (int tx = tx0; tx <= tx1; ++tx) {
                            const Cell& here = grid_[static_cast<std::size_t>(ty) * gw_ + tx];
                            const Cell& cell = here.stamp == stamp_ && here.gen == band.gen ? here : none;
                            ++stats.tiles;
                            const int bound = as_text ? std::max(cell.top_text, cell.top_shape + 1)
                                                      : std::max(cell.top_shape, cell.top_text + 1);
                            if (cell.floor >= 0 && r.x1 > static_cast<float>(tx * tile) && r.y1 > static_cast<float>(ty * tile))
                                need = raise(need, cell.floor, as_text);
                            for (std::uint32_t k = cell.head; k != no_link && need < bound; k = links_[k].next) {   // latest first: the highest, usually
                                const Entry& en = entries_[links_[k].id];
                                ++stats.tile_read;
                                if (en.b.x0 >= r.x1 || en.b.x1 <= r.x0 || en.b.y0 >= r.y1 || en.b.y1 <= r.y0) continue;
                                need = raise(need, en.layer, as_text);
                            }
                        }
                    }
                    return static_cast<std::uint16_t>(need);
                };
                std::uint16_t L = place(text);
                if (text && L > max_text_layer) { L = place(false); plan_.fell_back = true; }   // draw with the shapes
                ++stats.items;

                put(L);
                top = std::max(top, L);
                if (pane_area > 0 && L > pane_layer && r.x0 < pane.x1 && r.x1 > pane.x0 && r.y0 < pane.y1 && r.y1 > pane.y0) pane_area = 0;
                if (const float area = (r.x1 - r.x0) * (r.y1 - r.y0); !text && area > pane_area) { pane = r; pane_area = area; pane_layer = L; }
                const auto id = static_cast<std::uint32_t>(entries_.size());
                entries_.push_back(Entry{r, L});
                const bool wide = tx1 - tx0 + 1 >= wide_from;
                for (int ty = ty0; ty <= ty1; ++ty) {
                    Band& band = bands_[static_cast<std::size_t>(ty)];
                    if (band.stamp != stamp_) { band = Band{}; band.stamp = stamp_; }
                    if (wide) {
                        const bool covers = r.x0 <= 0.0f && r.x1 >= static_cast<float>(vw) && r.y0 <= static_cast<float>(ty * tile) &&
                                            r.y1 >= static_cast<float>(std::min((ty + 1) * tile, static_cast<int>(vh)));
                        if (covers) {   // above all the band held, its tiles too: they are none of this gen
                            const std::uint32_t gen = band.gen + 1;
                            band = Band{};
                            band.stamp = stamp_; band.gen = gen; band.floor = L;
                        } else {
                            links_.push_back({id, band.head});
                            band.head = static_cast<std::uint32_t>(links_.size() - 1);
                            int& top_of = (L & 1u) ? band.top_text : band.top_shape;
                            top_of = std::max(top_of, static_cast<int>(L));
                        }
                        continue;
                    }
                    int& band_top = (L & 1u) ? band.tile_text : band.tile_shape;
                    band_top = std::max(band_top, static_cast<int>(L));
                    for (int tx = tx0; tx <= tx1; ++tx) {
                        Cell& cell = grid_[static_cast<std::size_t>(ty) * gw_ + tx];
                        if (cell.stamp != stamp_ || cell.gen != band.gen) { cell = Cell{}; cell.stamp = stamp_; cell.gen = band.gen; }
                        const bool covers = r.x0 <= static_cast<float>(tx * tile) && r.y0 <= static_cast<float>(ty * tile) &&
                                            r.x1 >= static_cast<float>(std::min((tx + 1) * tile, static_cast<int>(vw))) &&
                                            r.y1 >= static_cast<float>(std::min((ty + 1) * tile, static_cast<int>(vh)));
                        if (covers) { cell.head = no_link; cell.floor = L; }
                        else {
                            links_.push_back({id, cell.head});
                            cell.head = static_cast<std::uint32_t>(links_.size() - 1);
                        }
                        int& top_of = (L & 1u) ? cell.top_text : cell.top_shape;
                        top_of = std::max(top_of, static_cast<int>(L));
                    }
                }
            }
        }

        // Emit layers bottom-up, each in list order, as runs of consecutive
        // instances of one batch. Adjacent layers of the same kind (an empty
        // layer between them) share a pass.
        for (std::uint16_t L = 0; L <= top; ++L) {
            const auto runs_begin = static_cast<std::uint32_t>(plan_.runs.size());
            for (const Piece& p : pieces_) {
                if (p.layer != L) continue;
                const auto piece = static_cast<std::uint32_t>(plan_.pieces.size());
                plan_.pieces.push_back(RunPiece{p.count, p.in.x0, p.in.y0, p.in.x1, p.in.y1});
                if (plan_.runs.size() > runs_begin) {
                    DrawRun& last = plan_.runs.back();
                    if (last.batch == p.batch && last.first + last.count == p.first) {
                        const Box in = both(Box{last.x0, last.y0, last.x1, last.y1}, p.in);
                        last.count += p.count;
                        last.x0 = in.x0; last.y0 = in.y0; last.x1 = in.x1; last.y1 = in.y1;
                        last.pieces_end = piece + 1;
                        continue;
                    }
                }
                plan_.runs.push_back(DrawRun{p.first, p.count, p.batch, p.in.x0, p.in.y0, p.in.x1, p.in.y1, piece, piece + 1});
            }
            close_step((L & 1u) ? PassStep::Kind::text : PassStep::Kind::shapes, runs_begin);
        }
    }

    /// Instances placed together: [first, first + count) of one batch, on one
    /// layer. One of this many takes no more.
    static constexpr std::uint32_t piece_from = 32;
    struct Piece { std::uint32_t first, count, batch; std::uint16_t layer; Box in; };
    struct Entry { Box b; std::uint16_t layer; };
    /// A tile: the entries that reach it (a chain through links_, the latest
    /// first), the layer of the last that covered it whole (-1: none; the
    /// entries are those since), and the highest layer of each class among
    /// them all (-1: none). It says so of the segment whose stamp it carries
    /// and of its band's `gen`, and of no other.
    static constexpr std::uint32_t no_link = 0xFFFFFFFFu;
    struct Cell {
        std::uint32_t head = no_link, stamp = 0, gen = 0;
        int floor = -1, top_shape = -1, top_text = -1;
    };
    struct Link { std::uint32_t id, next; };
    /// A band: one row of tiles, and the boxes at least `wide_from` tiles
    /// wide that reach it -- its own chain, floor (a box across the whole
    /// target and the whole band) and tops, as a tile's. Such a box is in no
    /// tile: a screen of text is fifty lines of ninety tiles each, and the
    /// paper under it every tile there is, and reading and writing each of
    /// those for every line was all that planning a terminal's frame did
    /// (37 us of it at 1600x1000; 2 us now). `tile_shape` / `tile_text`: the
    /// highest layer of each class its tiles hold, so that a box no tile can
    /// raise reads none; `gen`: its tiles are those that carry it (a box
    /// that covers the band is above all they held).
    static constexpr int wide_from = 8;
    struct Band {
        std::uint32_t head = no_link, stamp = 0, gen = 0;
        int floor = -1, top_shape = -1, top_text = -1;
        int tile_shape = -1, tile_text = -1;
    };

    FramePlan plan_;
    std::vector<std::uint32_t> sig_, sig_next_;   // what plan_ was made of (sign), and the list asked about now
    bool signed_ = false;
    std::vector<Piece> pieces_;
    std::uint32_t seg_batch_ = 0;   // the batch the segment being planned starts in
    std::vector<Entry> entries_;
    std::vector<Cell> grid_;
    std::vector<Band> bands_;
    std::vector<Link> links_;
    std::uint32_t stamp_ = 0;
    int gw_ = 0, gh_ = 0;
};

}  // namespace mayag::render
