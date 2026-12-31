#pragma once
// mayag::render::damage — which pixels a frame changes, from the two draw
// lists alone.
//
// A window that draws on the GPU draws the whole frame: the swapchain's
// image is not last frame's. But the COMPOSITOR keeps what it showed, and a
// present that says "only these boxes changed" (VK_KHR_incremental_present,
// wl_surface.damage_buffer) lets it repaint those boxes and nothing else --
// not the window, its shadow and the blur behind a translucent one, sixty
// times a second, for a cursor that blinked.
//
// The boxes come from the lists: instances that are the same bytes at the
// same place in the order, under the same clip, blend and texture, draw the
// same pixels. Never fewer pixels than differ; often a few more (a change
// under an opaque card still counts).

#include "draw_list.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace mayag::render {

/// Pixels [x0, x1) x [y0, y1) of the target.
struct DamageBox {
    std::int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

/// `box` among `out`, whose boxes never overlap and are `most` at most. One it
/// touches is joined with it; one too many, with the one that takes least of
/// what neither held (a screen whose every row has a letter changed is as many
/// letters: told as one box, it was all of the screen).
inline void join(std::vector<DamageBox>& out, DamageBox box, std::size_t most) {
    if (box.x1 <= box.x0 || box.y1 <= box.y0) return;
    // held by one that is there: nothing to do (a screen that moved is
    // one box after its first rows, and every row after them was taken
    // out, joined with it and put back)
    for (const DamageBox& o : out)
        if (o.x0 <= box.x0 && o.y0 <= box.y0 && o.x1 >= box.x1 && o.y1 >= box.y1) return;
    const auto with = [](const DamageBox& a, const DamageBox& b) {
        return DamageBox{std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
    };
    const auto area = [](const DamageBox& b) { return static_cast<std::int64_t>(b.x1 - b.x0) * (b.y1 - b.y0); };
    for (;;) {
        for (std::size_t i = 0; i < out.size();) {
            const DamageBox& o = out[i];
            if (o.x0 > box.x1 || o.x1 < box.x0 || o.y0 > box.y1 || o.y1 < box.y0) { ++i; continue; }
            box = with(box, o);
            out.erase(out.begin() + static_cast<std::ptrdiff_t>(i));
            i = 0;
        }
        if (out.size() < most || out.empty()) break;
        std::size_t best = 0;
        std::int64_t least = INT64_MAX;
        for (std::size_t i = 0; i < out.size(); ++i)
            if (const std::int64_t more = area(with(box, out[i])) - area(out[i]); more < least) { least = more; best = i; }
        box = with(box, out[best]);
        out.erase(out.begin() + static_cast<std::ptrdiff_t>(best));
    }
    out.push_back(box);
}

/// The pixels where `dl` drawn can differ from `prev` drawn into a `w` x `h`
/// target (the same clear, the same textures), as at most `most` boxes.
/// `changed` is dl.diff(prev). `out` empty: the same picture.
///
/// False: no telling short of the whole target -- so much changed that
/// boxes are not worth making.
[[nodiscard]] inline bool damage(const DrawList& dl, const DrawList& prev, std::span<const DrawList::Range> changed,
                                 int w, int h, std::vector<DamageBox>& out, std::size_t most = 8) {
    out.clear();
    if (w <= 0 || h <= 0 || most == 0) return false;
    constexpr std::size_t worth = 4096;   // instances read to bound the change: past it most of the frame is new
    std::size_t differ = 0;   // instances diff() could not vouch for
    for (const DrawList::Range& r : changed) differ += r.count;
    if (dl.any_away()) {
        // (what is away is told by its box, however many instances it is:
        // a minimap drawn anew is thousands, and one box)
        const auto& sp = dl.spans();
        auto s = sp.begin();
        for (const DrawList::Range& r : changed) {
            const std::size_t r0 = r.first, r1 = r0 + r.count;
            while (s != sp.end() && (s->away == 0 || static_cast<std::size_t>(s->first) + s->count <= r0)) ++s;
            for (auto t = s; t != sp.end() && t->first < r1; ++t)
                if (t->away != 0)
                    differ -= std::min(differ, std::min(r1, static_cast<std::size_t>(t->first) + t->count) - std::max<std::size_t>(r0, t->first));
        }
    }
    {
        // A screen that scrolled, a list that was rebuilt: that much of it
        // differs that boxes would say "all of it" in the end -- said now,
        // before megabytes of both lists are read to find it out.
        if (differ > 4 * worth) return false;
    }
    const Rect screen{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
    const auto scissor_of = [&](const Batch& batch) { return batch.clip.intersect(screen).pixel_snap_out().intersect(screen); };
    const auto add_rect = [&](const Rect& r) {
        if (r.empty()) return;
        join(out, {std::max(static_cast<std::int32_t>(std::floor(r.left())), 0), std::max(static_cast<std::int32_t>(std::floor(r.top())), 0),
                   std::min(static_cast<std::int32_t>(std::ceil(r.right())), w), std::min(static_cast<std::int32_t>(std::ceil(r.bottom())), h)}, most);
    };
    const auto add = [&](const Instance& in, const Rect& scissor) {
        if (scissor.empty()) return;
        // the quad the vertex shader emits: the shape, its antialiasing skirt, a shadow's reach
        const Rect shape{in.rect.x, in.rect.y, in.rect.z, in.rect.w};
        add_rect(shape.expand(kernel::quad_pad(in.kind, in.flags, in.params.x)).intersect(scissor));
    };
    const auto& a = prev.instances();
    const auto& b = dl.instances();
    const auto& ab = prev.batches();
    const auto& bb = dl.batches();
    // A span that is away (DrawList::Span) has no instances in its list:
    // what it can touch is its box, and nothing is the same as one of its.
    const bool any_away = prev.any_away() || dl.any_away();
    const auto add_span = [&](const DrawList::Span& s) { add_rect(Rect{s.x0, s.y0, s.x1 - s.x0, s.y1 - s.y0}.intersect(screen)); };
    const auto same = [&](std::size_t i, std::size_t j) {
        if (any_away && (prev.away_at(i) != nullptr || dl.away_at(j) != nullptr)) return false;
        return std::memcmp(&a[i], &b[j], sizeof(Instance)) == 0;
    };
    // Frosted glass shows the pixels under and around it, blurred: one that
    // reads a box that changed has changed too, all of it -- and the glass
    // over that one in turn (they come in list order, each after what it reads).
    const auto through_glass = [&] {
        if (out.empty()) return;
        for (const Batch& batch : bb) {
            if (batch.count == 0 || batch.first >= b.size() || !dl.backdrop_at(batch.first)) continue;   // a backdrop never shares a batch
            const Instance& in = b[batch.first];
            const Rect reads = Rect{in.rect.x, in.rect.y, in.rect.z, in.rect.w}.expand(kernel::backdrop_reach(in.params.x));
            bool hit = false;
            for (const DamageBox& o : out)
                hit = hit || (static_cast<float>(o.x0) < reads.right() && static_cast<float>(o.x1) > reads.left() &&
                              static_cast<float>(o.y0) < reads.bottom() && static_cast<float>(o.y1) > reads.top());
            if (hit) add(in, scissor_of(batch));
        }
    };

    std::size_t read = 0;   // instances read for their boxes
    // A row where a row was, drawn alike (one batch each): what one has and
    // the other has not, in order -- a letter that came moves all after it one
    // place on, and they are the same letters. False: they have little in
    // common, and the box of each is all there is to say. Of long ones that is
    // asked of three instances first (a screen that moved up a line is another
    // row in every place: the rows are memory nobody touched since they were
    // recorded, and reading both sides of every one was a twentieth of a
    // scrolling frame).
    const auto row = [&](const Instance* x, std::size_t nx, const Instance* y, std::size_t ny, Vec2 d, const Rect& scissor) {
        constexpr std::size_t kOther = 32, kAhead = 8;
        const auto alike = [&](std::size_t i, std::size_t j) { return std::memcmp(&x[i], &y[j], sizeof(Instance)) == 0; };
        if (nx > kOther && ny > kOther && !alike(0, 0) && !alike(nx / 2, ny / 2) && !alike(nx - 1, ny - 1)) return false;
        const Instance* other[kOther];
        std::size_t n = 0;
        for (std::size_t i = 0, j = 0; i < nx || j < ny;) {
            if (i < nx && j < ny && alike(i, j)) { ++i; ++j; continue; }
            std::size_t gone = i < nx ? 1 : 0, come = j < ny ? 1 : 0;   // (neither is found again: one for the other)
            for (std::size_t k = 1; k <= kAhead && i < nx && j < ny; ++k) {
                if (j + k < ny && alike(i, j + k)) { gone = 0; come = k; break; }
                if (i + k < nx && alike(i + k, j)) { gone = k; come = 0; break; }
            }
            if (n + gone + come > kOther) return false;
            while (gone-- > 0) other[n++] = &x[i++];
            while (come-- > 0) other[n++] = &y[j++];
        }
        read += n;
        for (std::size_t k = 0; k < n; ++k) {
            Instance in = *other[k];
            if (d.x != 0.0f || d.y != 0.0f) DrawList::translate(in, d);
            add(in, scissor);
        }
        return true;
    };

    // the batch an instance is drawn in (null: none), from where the last one asked for was
    struct Finder {
        const std::vector<Batch>* batches;
        std::size_t at = 0;
        [[nodiscard]] const Batch* operator()(std::size_t i) noexcept {
            const auto& v = *batches;
            if (at >= v.size() || v[at].first > i || static_cast<std::size_t>(v[at].first) + v[at].count <= i) {
                const auto it = std::upper_bound(v.begin(), v.end(), i, [](std::size_t k, const Batch& x) { return k < x.first; });
                if (it == v.begin()) return nullptr;
                at = static_cast<std::size_t>(it - v.begin()) - 1;
                // (an empty batch may sit at the same place: the one that holds it is the last before it)
                while (at > 0 && v[at].count == 0) --at;
            }
            return static_cast<std::size_t>(v[at].first) <= i && i < static_cast<std::size_t>(v[at].first) + v[at].count ? &v[at] : nullptr;
        }
    };
    Finder in_a{&ab}, in_b{&bb};
    // a stretch of one list: what is away by its span's box, its groups by theirs, the rest instance by instance
    const auto add_stretch = [&](const DrawList& l, Finder& in, std::size_t from, std::size_t to) {
        const auto& groups = l.groups();
        auto g = std::lower_bound(groups.begin(), groups.end(), from,
                                  [](const DrawList::Group& x, std::size_t at) { return static_cast<std::size_t>(x.first) + x.count <= at; });
        const Batch* scissor_for = nullptr;   // the batch `scissor` is of
        Rect scissor{};
        for (std::size_t k = from; k < to;) {
            if (const DrawList::Span* s = l.away_at(k)) {
                add_span(*s);
                k = std::min(to, static_cast<std::size_t>(s->first) + s->count);
                continue;
            }
            const Batch* batch = in(k);
            if (batch == nullptr) { ++k; continue; }
            if (batch != scissor_for) { scissor = scissor_of(*batch); scissor_for = batch; }
            while (g != groups.end() && static_cast<std::size_t>(g->first) + g->count <= k) ++g;
            if (g != groups.end() && g->first <= k) {   // in a line of text or a strip of bars: their box holds it
                if (!scissor.empty()) add_rect(Rect{g->x0, g->y0, g->x1 - g->x0, g->y1 - g->y0}.intersect(scissor));
                k = std::min<std::size_t>(static_cast<std::size_t>(g->first) + g->count,
                                          static_cast<std::size_t>(batch->first) + batch->count);
                continue;
            }
            if (++read > worth) return false;
            add(l.instances()[k], scissor);
            ++k;
        }
        return true;
    };

    // (as many in all is not enough: a row that got a letter and one further
    // down that lost one leave every row between them one place off)
    const auto lined_up = [&] {
        return std::ranges::equal(prev.spans(), dl.spans(), [](const DrawList::Span& x, const DrawList::Span& y) { return x.first == y.first && x.count == y.count; });
    };
    if (a.size() == b.size() && dl.same_batches(prev) && lined_up()) {
        // the same shapes in the same places in the list: each against its
        // own. Where many differ (a screen of text that moved up a line: every
        // glyph of it), a line of text or a strip of bars is taken by its box
        // in either list, as add_stretch takes it -- reading each glyph of a
        // screen to bound what its lines bound already was a sixth of a
        // scrolling frame, and gave up at `worth` with nothing to show.
        const bool coarse = differ > 256;
        const auto& ga = prev.groups();
        const auto& gb = dl.groups();
        auto ia = ga.begin(), ib = gb.begin();
        std::size_t at = 0;
        for (const DrawList::Range& r : changed)
            for (std::size_t k = r.first; k < static_cast<std::size_t>(r.first) + r.count && k < b.size();) {
                if (any_away) {
                    // away in either, and vouched for by nothing (diff): all
                    // it can touch, and what the other list has in its place
                    const DrawList::Span* sa = prev.away_next(k);
                    const DrawList::Span* sb = dl.away_next(k);
                    const bool wa = sa != nullptr && sa->first <= k, wb = sb != nullptr && sb->first <= k;
                    if (wa && wb && k == sa->first && sa->first == sb->first && sa->count == sb->count && sa->d.x == sb->d.x && sa->d.y == sb->d.y &&
                        static_cast<std::size_t>(r.first) + r.count >= static_cast<std::size_t>(sa->first) + sa->count) {
                        // another recording where one was, as long and at the
                        // same offset (a row a key was typed over)
                        const auto& ra = prev.kept(*sa).instances;
                        const auto& rb = dl.kept(*sb).instances;
                        const Batch* batch = in_b(k);
                        if (batch == nullptr || k + sa->count > static_cast<std::size_t>(batch->first) + batch->count ||
                            !row(ra.data(), sa->count, rb.data(), sb->count, sa->d, scissor_of(*batch))) {
                            add_span(*sa);
                            add_span(*sb);
                        }
                        if (read > worth) return false;
                        k += sa->count;
                        continue;
                    }
                    if (wa || wb) {
                        std::size_t e = std::min<std::size_t>(static_cast<std::size_t>(r.first) + r.count, b.size());
                        for (const DrawList::Span* s : {sa, sb})
                            if (s != nullptr) e = std::min(e, s->first <= k ? static_cast<std::size_t>(s->first) + s->count : static_cast<std::size_t>(s->first));
                        if (!add_stretch(prev, in_a, k, e) || !add_stretch(dl, in_b, k, e)) return false;
                        k = e;
                        continue;
                    }
                }
                while (at < bb.size() && bb[at].first + bb[at].count <= k) ++at;
                if (at == bb.size() || bb[at].first > k) { ++k; continue; }   // in no batch: never drawn
                const Rect scissor = scissor_of(bb[at]);
                if (coarse) {
                    while (ia != ga.end() && static_cast<std::size_t>(ia->first) + ia->count <= k) ++ia;
                    while (ib != gb.end() && static_cast<std::size_t>(ib->first) + ib->count <= k) ++ib;
                    if (ia != ga.end() && ia->first <= k && ib != gb.end() && ib->first <= k) {
                        if (!scissor.empty() && !(ia->first == k && ib->first == k && row(&a[k], ia->count, &b[k], ib->count, Vec2{}, scissor))) {
                            add_rect(Rect{ia->x0, ia->y0, ia->x1 - ia->x0, ia->y1 - ia->y0}.intersect(scissor));
                            add_rect(Rect{ib->x0, ib->y0, ib->x1 - ib->x0, ib->y1 - ib->y0}.intersect(scissor));
                        }
                        k = std::min({static_cast<std::size_t>(ia->first) + ia->count, static_cast<std::size_t>(ib->first) + ib->count,
                                      static_cast<std::size_t>(bb[at].first) + bb[at].count});
                        continue;
                    }
                }
                if (same(k, k)) { ++k; continue; }
                if (++read > worth) return false;
                add(a[k], scissor);
                add(b[k], scissor);
                ++k;
            }
        through_glass();
        return true;
    }

    // Some came or went. Both lists are the same as far as `head`. Past it,
    // what both replayed from one recording at one place (a span) is the same
    // pixels wherever it lies in the list: those are anchors, taken in order,
    // and each stretch between two anchors is compared on its own -- what is
    // left of it once its common head and tail are taken off is what changed.
    // (A key typed into a row moves every instance after it one place on:
    // the rows below and the minimap are anchors, and only the row is read.)
    const auto same_state = [](const Batch& x, const Batch& y) {
        return x.texture == y.texture && x.blend == y.blend && x.clip.origin.x == y.clip.origin.x && x.clip.origin.y == y.clip.origin.y &&
               x.clip.size.x == y.clip.size.x && x.clip.size.y == y.clip.size.y;
    };
    const std::size_t na = a.size(), nb = b.size(), both = std::min(na, nb);
    std::size_t compared = 0;
    constexpr std::size_t patience = 32768;   // instances compared to find what did not change
    const auto alike = [&](std::size_t i, std::size_t j) {
        const Batch* x = in_a(i);
        const Batch* y = in_b(j);
        if (x == nullptr || y == nullptr) return x == y && same(i, j);
        return same_state(*x, *y) && same(i, j);
    };
    // the first instance that differs, or is drawn another way: diff() told the block it is in
    std::size_t head = changed.empty() ? both : std::min<std::size_t>(changed.front().first, both);
    {
        // the batches agree as far as they are the same batches
        std::size_t agree = 0;
        for (std::size_t i = 0, j = 0, ua = 0, ub = 0; i < ab.size() && j < bb.size() && same_state(ab[i], bb[j]);) {
            const std::size_t n = std::min<std::size_t>(ab[i].count - ua, bb[j].count - ub);
            agree += n; ua += n; ub += n;
            if (ua == ab[i].count) { ++i; ua = 0; }
            if (ub == bb[j].count) { ++j; ub = 0; }
        }
        head = std::min(head, agree);
    }
    const auto gap = [&](std::size_t a0, std::size_t a1, std::size_t b0, std::size_t b1) {
        while (a0 < a1 && b0 < b1 && compared < patience && alike(a0, b0)) { ++a0; ++b0; ++compared; }
        while (a0 < a1 && b0 < b1 && compared < patience && alike(a1 - 1, b1 - 1)) { --a1; --b1; ++compared; }
        return add_stretch(prev, in_a, a0, a1) && add_stretch(dl, in_b, b0, b1);
    };
    // the batch all of an anchor is drawn in, if it is one
    const auto whole_in = [](Finder& in, const auto& x) -> const Batch* {
        const Batch* of = in(x.first);
        return of != nullptr && static_cast<std::size_t>(x.first) + x.count <= static_cast<std::size_t>(of->first) + of->count ? of : nullptr;
    };
    // The anchors: spans past `head`, none inside another, in list order.
    struct Anchor { std::uint32_t first, count; std::uint64_t id; Vec2 d; const DrawList::Span* span; };
    const auto anchors_of = [&](const DrawList& l, std::vector<Anchor>& into) {
        into.clear();
        for (const DrawList::Span& sp : l.spans())
            if (sp.first >= head && sp.count != 0) into.push_back({sp.first, sp.count, sp.id, sp.d, &sp});
        std::sort(into.begin(), into.end(), [](const Anchor& x, const Anchor& y) { return x.first != y.first ? x.first < y.first : x.count > y.count; });
        std::size_t kept = 0, end = 0;
        for (const Anchor& x : into)
            if (x.first >= end) { into[kept++] = x; end = static_cast<std::size_t>(x.first) + x.count; }
        into.resize(kept);
    };
    std::vector<Anchor> sa, sb;
    anchors_of(prev, sa);
    anchors_of(dl, sb);
    // each of prev's against the next of dl's that is the same replay (they keep their order)
    std::vector<std::pair<std::uint64_t, std::uint32_t>> by_id;   // dl's anchors: id, index
    by_id.reserve(sb.size());
    for (std::uint32_t j = 0; j < sb.size(); ++j) by_id.emplace_back(sb[j].id, j);
    std::sort(by_id.begin(), by_id.end());
    std::size_t pa = head, pb = head, next = 0;
    // Between two anchors, the recordings that stand in the same places (rows
    // that changed), each against the one it took the place of. One that has
    // no such (a row that was empty got its first letter) is in the gap before
    // the next that has: it alone is told whole, not every row after it.
    std::vector<Instance> moved_a, moved_b;
    const auto between = [&](std::size_t a1, std::size_t b1) {
        constexpr std::size_t kNear = 16;   // (so many places on it is looked for)
        const auto within = [](const std::vector<Anchor>& v, std::size_t from, std::size_t to) {
            const auto first = std::lower_bound(v.begin(), v.end(), from, [](const Anchor& x, std::size_t at) { return x.first < at; });
            auto last = first;
            while (last != v.end() && static_cast<std::size_t>(last->first) + last->count <= to) ++last;
            return std::span<const Anchor>{first, last};
        };
        const auto ra = within(sa, pa, a1), rb = within(sb, pb, b1);
        std::size_t from = 0;
        for (const Anchor& x : ra) {
            std::size_t j = from;
            const std::size_t end = std::min(rb.size(), from + kNear);
            while (j < end && (rb[j].d.x != x.d.x || rb[j].d.y != x.d.y)) ++j;
            if (j == end) continue;
            const Anchor& y = rb[j];
            from = j + 1;
            if (!gap(pa, x.first, pb, y.first)) return false;
            pa = static_cast<std::size_t>(x.first) + x.count;
            pb = static_cast<std::size_t>(y.first) + y.count;
            const Batch *bx = whole_in(in_a, x), *by = whole_in(in_b, y);
            // (one kept away and one in the list: a row that grew past what is worth keeping)
            const bool away = x.span->away != 0 && y.span->away != 0;
            const auto stands = [&](const DrawList& l, const Anchor& at, std::vector<Instance>& moved) {
                if (at.span->away == 0) return &l.instances()[at.first];
                const auto& kept = l.kept(*at.span).instances;
                if (away) return kept.data();
                moved.assign(kept.begin(), kept.begin() + at.count);
                for (Instance& in : moved) DrawList::translate(in, at.d);
                return static_cast<const Instance*>(moved.data());
            };
            const bool told = bx != nullptr && by != nullptr && same_state(*bx, *by) &&
                              row(stands(prev, x, moved_a), x.count, stands(dl, y, moved_b), y.count, away ? x.d : Vec2{}, scissor_of(*by));
            if (read > worth) return false;
            if (!told && (!add_stretch(prev, in_a, x.first, pa) || !add_stretch(dl, in_b, y.first, pb))) return false;
        }
        return gap(pa, a1, pb, b1);
    };
    for (const Anchor& x : sa) {
        if (x.first < pa) continue;
        const Anchor* y = nullptr;
        for (auto it = std::lower_bound(by_id.begin(), by_id.end(), std::pair<std::uint64_t, std::uint32_t>{x.id, static_cast<std::uint32_t>(next)});
             it != by_id.end() && it->first == x.id; ++it) {
            const Anchor& c = sb[it->second];
            if (c.first >= pb && c.count == x.count && c.d.x == x.d.x && c.d.y == x.d.y) { y = &c; next = it->second + 1; break; }
        }
        if (y == nullptr) continue;
        // the same pixels only if drawn the same way, all of it in one batch on each side
        const Batch *bx = whole_in(in_a, x), *by = whole_in(in_b, *y);
        if (bx == nullptr || by == nullptr || !same_state(*bx, *by)) continue;
        if (!between(x.first, y->first)) return false;
        pa = static_cast<std::size_t>(x.first) + x.count;
        pb = static_cast<std::size_t>(y->first) + y->count;
    }
    if (!between(na, nb)) return false;
    through_glass();
    return true;
}

}  // namespace mayag::render
