// tests/test_editor.cpp — the code editor's text model and syntax layer.
//
// Pure data, no window: every behaviour a user would notice (multi-cursor
// edits, auto-pairs, undo grouping, folding, find, highlighting) asserted
// against exact text and positions.

#include <mayag/editor/buffer.hpp>
#include <mayag/editor/changes.hpp>
#include <mayag/widget/fuzzy.hpp>
#include <mayag/widget/diff_view.hpp>

#include <cstdio>
#include <random>
#include <string>

using namespace mayag;
using namespace mayag::editor;

static int failures = 0, checks = 0;
static void check(bool c, const std::string& what) {
    ++checks;
    if (!c) { ++failures; std::printf("  FAIL  %s\n", what.c_str()); }
}
static void section(const char* s) { std::printf("%s\n", s); }

static EditorState ed(std::string_view text, std::string_view lang = "C++") {
    auto e = EditorState::from_text(text, &language_named(lang));
    return e;
}

static void test_basic_editing() {
    section("editing");
    auto e = ed("hello");
    e.set_cursor({0, 5});
    e.insert_text(" world");
    check(e.text() == "hello world", "insert at end");
    e.newline();
    check(e.line_count() == 2 && e.cursor() == Pos{1, 0}, "enter splits the line");
    e.backspace();
    check(e.text() == "hello world" && e.cursor() == Pos{0, 11}, "backspace at col 0 joins lines");

    auto f = ed("    int x;");
    f.set_cursor({0, 10});
    f.newline();
    check(f.line(1) == "    " && f.cursor() == Pos{1, 4}, "enter keeps indentation");

    auto g = ed("");
    g.insert_text("{");
    check(g.text() == "{}" && g.cursor() == Pos{0, 1}, "{ auto-closes");
    g.newline();
    check(g.text() == "{\n    \n}" && g.cursor() == Pos{1, 4}, "enter between {} opens an indented block");
    g.insert_text("f");
    g.insert_text("(");
    check(g.line(1) == "    f()", "( auto-closes (got '" + g.line(1) + "')");
    g.insert_text(")");
    check(g.line(1) == "    f()" && g.cursor() == Pos{1, 7}, "typing ) over the auto closer moves past it");
    g.set_cursor({1, 6});
    g.backspace();
    check(g.line(1) == "    f", "backspace inside () deletes the pair");

    auto q = ed("x = ");
    q.set_cursor({0, 4});
    q.insert_text("\"");
    check(q.text() == "x = \"\"", "quote pairs after a space");
    auto q2 = ed("don");
    q2.set_cursor({0, 3});
    q2.insert_text("'");
    check(q2.text() == "don'", "apostrophe after a letter does not pair");

    auto w = ed("value");
    w.select_all();
    w.insert_text("(");
    check(w.text() == "(value)", "( wraps a selection");

    auto t = ed("x");
    t.set_cursor({0, 0});
    t.tab();
    check(t.text() == "    x", "tab inserts to the next stop");
    t.backspace();
    check(t.text() == "x", "backspace in leading spaces removes a whole indent level");

    auto h = ed("    int x;");
    h.set_cursor({0, 10});
    h.move_home(false);
    check(h.cursor() == Pos{0, 4}, "home goes to the first non-blank");
    h.move_home(false);
    check(h.cursor() == Pos{0, 0}, "home again goes to column 0");

    auto u = ed("a\xC3\xA9z");   // aéz
    u.set_cursor({0, 1});
    u.move_right(false);
    check(u.cursor() == Pos{0, 3}, "right steps over a whole UTF-8 character");
    u.backspace();
    check(u.text() == "az", "backspace deletes the whole character");
}

static void test_words_and_lines() {
    section("words and lines");
    auto e = ed("foo.bar_baz(1, 2)");
    e.set_cursor({0, 0});
    e.move_word_right(false);
    check(e.cursor() == Pos{0, 3}, "word right stops at punctuation");
    e.move_word_right(false);
    check(e.cursor() == Pos{0, 4}, "then over the punctuation");
    e.move_word_right(false);
    check(e.cursor() == Pos{0, 11}, "underscore is part of a word");
    e.delete_word(false);
    check(e.text() == "foo.(1, 2)", "alt-backspace deletes the word");

    auto l = ed("one\ntwo\nthree");
    l.set_cursor({1, 1});
    l.move_lines(-1);
    check(l.text() == "two\none\nthree" && l.cursor() == Pos{0, 1}, "alt-up moves the line, caret follows");
    l.move_lines(+1);
    l.move_lines(+1);
    check(l.text() == "one\nthree\ntwo", "alt-down twice");
    l.duplicate_lines();
    check(l.text() == "one\nthree\ntwo\ntwo", "duplicate line");
    l.delete_lines();
    check(l.text() == "one\nthree\ntwo", "delete line");
    l.set_cursor({0, 0});
    l.join_lines();
    check(l.line(0) == "one three", "join lines with one space");

    auto c = ed("int a;\n  int b;\n\nint c;");
    c.select_all();
    c.toggle_comment();
    check(c.line(0) == "// int a;" && c.line(1) == "//   int b;" && c.line(2).empty(),
          "toggle comment at the shallowest indent, skipping blanks");
    c.toggle_comment();
    check(c.text() == "int a;\n  int b;\n\nint c;", "toggle comment again restores the text exactly");
    c.indent();
    check(c.line(0) == "    int a;" && c.line(2).empty(), "indent skips blank lines");
    c.outdent();
    check(c.text() == "int a;\n  int b;\n\nint c;", "outdent reverses it");
}

static void test_multicursor() {
    section("multiple cursors");
    auto e = ed("let a = foo;\nlet b = foo;\nlet c = foo;");
    e.set_cursor({0, 9});
    e.select_next_occurrence();
    check(e.sels.size() == 1 && e.text_in(e.primary_sel().range()) == "foo", "cmd-d selects the word");
    e.select_next_occurrence();
    e.select_next_occurrence();
    check(e.sels.size() == 3, "cmd-d twice more adds the next two occurrences");
    e.insert_text("bar");
    check(e.text() == "let a = bar;\nlet b = bar;\nlet c = bar;", "typing replaces every selection");
    e.undo();
    check(e.text() == "let a = foo;\nlet b = foo;\nlet c = foo;" && e.sels.size() == 3,
          "one undo restores the text and all three selections");

    auto v = ed("aaa\nbbb\nccc");
    v.set_cursor({0, 1});
    v.add_cursor_vertical(+1);
    v.add_cursor_vertical(+1);
    check(v.sels.size() == 3, "cmd-alt-down adds carets below");
    v.insert_text("X");
    check(v.text() == "aXaa\nbXbb\ncXcc", "each caret types");
    v.backspace();
    check(v.text() == "aaa\nbbb\nccc", "each caret deletes");

    auto all = ed("x y x z x");
    all.set_cursor({0, 0});
    all.select_all_occurrences();
    check(all.sels.size() == 3, "select all occurrences");

    auto ov = ed("abcdef");
    ov.set_cursor({0, 2});
    ov.add_cursor_at({0, 2});
    check(ov.sels.size() == 1, "alt-click on an existing caret removes it instead of duplicating");
    ov.add_cursor_at({0, 4});
    ov.move_right(true);
    ov.move_right(true);
    check(ov.sels.size() == 1, "selections that grow into each other merge");

    auto pc = ed("a\nb\nc");
    pc.set_cursor({0, 1});
    pc.add_cursor_vertical(1);
    pc.add_cursor_vertical(1);
    pc.paste("1\n2\n3");
    check(pc.text() == "a1\nb2\nc3", "a 3-line paste into 3 carets distributes one line each");
}

static void test_undo() {
    section("undo");
    auto e = ed("");
    e.insert_text("h"); e.insert_text("e"); e.insert_text("y");
    e.insert_text(" ");
    e.insert_text("y"); e.insert_text("o");
    check(e.text() == "hey yo", "typed");
    e.undo();
    check(e.text() == "hey ", "undo removes the last word, not the last letter");
    e.undo();
    check(e.text() == "hey", "the space was its own step");
    e.undo();
    check(e.text().empty(), "then the first word");
    e.redo(); e.redo(); e.redo();
    check(e.text() == "hey yo", "redo replays it all");
    check(e.dirty(), "an edited buffer is dirty");
    e.mark_saved();
    check(!e.dirty(), "saved is clean");
    e.insert_text("!");
    check(e.dirty(), "edit after save is dirty");
    e.undo();
    check(!e.dirty(), "undo back to the saved state is clean again");
    e.set_cursor({0, 0});
    e.insert_text("x");
    e.set_cursor({0, 5});
    e.insert_text("z");
    e.undo();
    check(e.text() == "xhey yo", "moving the caret ends an undo group");
}

static void test_folding() {
    section("folding");
    auto e = ed("fn a() {\n    one;\n    two;\n}\nfn b() {}", "Rust");
    check(e.foldable(0) && e.fold_end(0) == 2, "a block folds by indentation");
    check(!e.foldable(4), "a one-line block does not");
    e.set_cursor({1, 2});
    e.fold_at_cursor();
    check(e.folds.contains(0) && e.cursor().line == 0, "fold at caret folds the enclosing block, caret moves out");
    check(e.visual_lines() == std::vector<int>({0, 3, 4}), "hidden lines leave the display");
    e.move_vertical(1, false);
    check(e.cursor().line == 3, "down skips the folded lines");
    e.set_cursor({2, 0});
    check(e.folds.empty(), "putting the caret inside a fold opens it");
    e.toggle_fold(0);
    e.set_cursor({4, 0});
    e.insert_text("x");
    check(e.folds.contains(0), "an edit below a fold keeps it");
    e.set_cursor({0, 0});
    e.newline();
    check(e.folds.contains(1) && e.visual_lines()[1] == 1, "an edit above shifts the fold with its lines");
}

static void test_find() {
    section("find");
    auto e = ed("Foo foo food\nfoo_bar foo");
    check(e.find_all("foo").size() == 5, "plain find is case-insensitive by default");
    check(e.find_all("foo", {.case_sensitive = true}).size() == 4, "case-sensitive");
    check(e.find_all("foo", {.whole_word = true}).size() == 3, "whole word skips food and foo_bar");
    check(e.find_all("fo+d", {.regex = true}).size() == 1, "regex");
    check(e.find_all("(", {.regex = true}).empty(), "an invalid regex matches nothing instead of throwing");
    const auto hits = e.find_all("foo", {.case_sensitive = true, .whole_word = true});
    e.replace_ranges(hits, "baz");
    check(e.text() == "Foo baz food\nfoo_bar baz", "replace all");
    e.undo();
    check(e.text() == "Foo foo food\nfoo_bar foo", "replace all is one undo step");
    auto r = ed("a1 b22 c333");
    r.replace_ranges(r.find_all("([a-z])(\\d+)", {.regex = true}), "$2$1", "([a-z])(\\d+)");
    check(r.text() == "1a 22b 333c", "regex replace with capture groups");
}

static void test_brackets() {
    section("brackets");
    auto e = ed("f(a[1], {b});");
    const auto m = e.match_bracket({0, 1});
    check(m && m->second == Pos{0, 11}, "( matches its )");
    const auto n = e.match_bracket({0, 10});
    check(n && n->second == Pos{0, 8}, "the caret just after } finds {");
}

static void test_syntax() {
    section("syntax");
    const auto kinds = [](const Language& l, std::string_view s) {
        std::vector<Span> sp;
        highlight_line(l, s, {}, sp);
        std::string out;
        for (auto& x : sp) out += std::to_string(static_cast<int>(x.kind)) + " ";
        return std::pair{sp, out};
    };
    const auto& cpp = language_named("C++");
    auto [sp, _] = kinds(cpp, "constexpr int foo(Bar b) { return b.size + 42; } // done");
    const auto kind_of = [&](std::string_view src, std::string_view word) {
        for (auto& x : sp) if (src.substr(x.start, x.end - x.start) == word) return x.kind;
        return Tok::count;
    };
    const std::string_view src = "constexpr int foo(Bar b) { return b.size + 42; } // done";
    check(kind_of(src, "constexpr") == Tok::keyword, "keyword");
    check(kind_of(src, "int") == Tok::type, "builtin type");
    check(kind_of(src, "foo") == Tok::function, "name( is a function");
    check(kind_of(src, "Bar") == Tok::type, "Capitalised is a type");
    check(kind_of(src, "size") == Tok::property, ".name is a property");
    check(kind_of(src, "42") == Tok::number, "number");
    check(kind_of(src, "// done") == Tok::comment, "line comment");

    std::vector<Span> s2;
    const LineState st = highlight_line(cpp, "int x; /* start", {}, s2);
    check(st.block_comment == 1, "an open block comment carries to the next line");
    s2.clear();
    const LineState st2 = highlight_line(cpp, "still */ int y;", st, s2);
    check(st2.block_comment == 0 && s2.front().kind == Tok::comment && s2.back().kind == Tok::punct,
          "and ends where it closes");

    const auto& py = language_named("Python");
    std::vector<Span> s3;
    const LineState ps = highlight_line(py, "x = \"\"\"doc", {}, s3);
    check(ps.string != 0, "python triple-quoted strings span lines");

    const auto& rs = language_named("Rust");
    std::vector<Span> s4;
    highlight_line(rs, "fn f<'a>(x: &'a str) { println!(\"{x}\"); }", {}, s4);
    bool lifetime = false, mac = false;
    const std::string_view r = "fn f<'a>(x: &'a str) { println!(\"{x}\"); }";
    for (auto& x : s4) {
        if (r.substr(x.start, x.end - x.start) == "'a") lifetime |= x.kind == Tok::special;
        if (r.substr(x.start, x.end - x.start) == "println!") mac |= x.kind == Tok::macro;
    }
    check(lifetime && mac, "rust lifetimes and macros");

    check(language_for("src/main.rs").name == "Rust" && language_for("a.tsx").name == "TSX" && language_for("a.ts").name == "TypeScript" &&
          language_for("README").name == "Plain Text", "language from file extension");
    check(language_for("/etc/nginx/nginx.conf").name == "Config" && language_for("deploy/k8s.yaml").name == "YAML" &&
          language_for("x/CMakeLists.txt").name == "CMake" && language_for("Dockerfile.dev").name == "Dockerfile" &&
          language_for("Makefile").name == "Makefile" && language_for(".env").name == "Config" &&
          language_for("notes.txt").name == "Plain Text", "config dialects by whole name, extension, then stem");
    {
        const auto& y = language_named("YAML");
        bool key = false, url_key = false;
        for (const auto& x : kinds(y, "  - name: web  # svc").first) key = key || (x.kind == Tok::property && x.end - x.start == 4);
        for (const auto& x : kinds(y, "http://x").first) url_key = url_key || x.kind == Tok::property;
        check(key && !url_key, "yaml: `- key:` is a property, a URL is not");
    }
    {
        const auto has = [&](const Language& l, std::string_view text, std::string_view word, Tok k, LineState in = {}) {
            std::vector<Span> out;
            highlight_line(l, text, in, out);
            const auto at = text.find(word);
            for (const auto& x : out) if (x.start <= at && at < x.end) return x.kind == k;
            return k == Tok::text;
        };
        const auto& cm = language_named("CMake");
        std::vector<Span> none;
        const LineState open = highlight_line(cm, "#[[ one", {}, none);
        check(open.block_comment == 1 && has(cm, "two ]] set(V main.cpp) # x", "two", Tok::comment, open) &&
              has(cm, "two ]] set(V main.cpp) # x", "set", Tok::function, open) &&
              has(cm, "two ]] set(V main.cpp) # x", "cpp", Tok::text, open), "cmake: a bracket comment takes lines; main.cpp is a file");
        check(has(language_named("Shell"), "tar xf a.tgz", "tgz", Tok::text) && has(cpp, "n = a.size;", "size", Tok::property),
              "a.b is a member where the language has members");
        check(has(language_named("TOML"), "[[bin]]", "]]", Tok::type), "toml: [[table]] is one header");
        Language ml = mayag::editor::detail::sorted(Language{.name = "ML", .line_comment = "--", .juxtaposed = true, .pod = true, .line_string = "\\\\"});
        check(has(ml, "x = Just (y) + go(z)", "Just", Tok::type) && has(ml, "x = Just (y) + go(z)", "go", Tok::function),
              "where a function stands before its argument, only f(x) is a call");
        const LineState doc = highlight_line(ml, "=head1 NAME", {}, none);
        check(doc.block_comment == 1 && has(ml, "sub f", "sub", Tok::comment, doc) &&
              highlight_line(ml, "=cut", doc, none).block_comment == 0 && has(ml, "x =pod", "pod", Tok::text),
              "documentation runs from =word to =cut");
        check(has(ml, "s = \\\\one -- two", "two", Tok::string), "a line string takes the rest of its line");
        Language dl = mayag::editor::detail::sorted(Language{.name = "D", .line_comment = "//", .block_open = "/*", .block_close = "*/",
                                                             .block_open2 = "/+", .block_close2 = "+/"});
        const LineState deep = highlight_line(dl, "/+ a /+ b +/", {}, none);
        check(deep.block_comment == 1 && deep.more == 1 && has(dl, "c +/ x /* d */ y", "c", Tok::comment, deep) &&
              has(dl, "c +/ x /* d */ y", "x", Tok::text, deep) && has(dl, "c +/ x /* d */ y", "d", Tok::comment, deep) &&
              highlight_line(dl, "c +/ x", deep, none) == LineState{}, "a second block comment nests and takes lines");
        const LineState rawst = highlight_line(rs, "let s = r#\"a \"b\"", {}, none);
        check(rawst.string == 5 && rawst.more == 1 && has(rs, "c \" d\"# + 1; // e", "d", Tok::string, rawst) &&
              has(rs, "c \" d\"# + 1; // e", "e", Tok::comment, rawst) &&
              highlight_line(rs, "c\"# x", rawst, none) == LineState{} && has(rs, "f(br\"x\", r)", "x", Tok::string),
              "rust: a raw string ends at its own count of #");
        check(has(language_named("Go"), "type shape struct {", "shape", Tok::type) &&
              has(language_named("Python"), "class point(base):", "point", Tok::type) &&
              has(language_named("TypeScript"), "function pick<T>(x: T) {}", "pick", Tok::function) &&
              has(cpp, "struct point { int x; };", "point", Tok::type), "the name a keyword introduces is what it says");
        const auto& mk = language_named("Makefile");
        check(has(mk, "\t$(CC) -o $@ $(shell ls)", "CC", Tok::special) && has(mk, "\t$(CC) -o $@ $(shell ls)", "@", Tok::special) &&
              has(mk, "\t$(CC) -o $@ $(shell ls)", "shell", Tok::text), "make: $(NAME) and $@ are variables");

        // what a line leaves the next one in: a heredoc, a raw string, a literal of words
        const auto& sh = language_named("Shell");
        const LineState here = highlight_line(sh, "cat <<-EOF # note", {}, none);
        check(here.string == mayag::editor::detail::str_heredoc && has(sh, "cat <<-EOF # note", "note", Tok::comment) &&
              has(sh, "if x", "if", Tok::string, here) && highlight_line(sh, "EOFS", here, none) == here &&
              highlight_line(sh, "\tEOF", here, none) == LineState{} &&
              highlight_line(sh, "cat <<< word", {}, none) == LineState{} && highlight_line(sh, "x=$((1<<2))", {}, none) == LineState{},
              "shell: a heredoc runs to the line that is its terminator");
        const LineState rawcpp = highlight_line(cpp, "auto s = R\"x(a )\" b", {}, none);
        check(rawcpp.string == mayag::editor::detail::str_paren_raw && has(cpp, "c )y\" d )x\" + e;", "d", Tok::string, rawcpp) &&
              has(cpp, "c )y\" d )x\" + e;", "e", Tok::text, rawcpp) && has(cpp, "f(R\"(a \"b\" c)\", g)", "b", Tok::string) &&
              has(cpp, "f(R\"(a \"b\" c)\", g)", "g", Tok::text), "c++: a raw string ends at its own delimiter");
        const auto& ts = language_named("TypeScript");
        check(has(ts, "if (!/^\\d+\"$/.test(s)) x = a / 2 / b;", "d+", Tok::string) &&
              has(ts, "if (!/^\\d+\"$/.test(s)) x = a / 2 / b;", "test", Tok::function) &&
              has(ts, "if (!/^\\d+\"$/.test(s)) x = a / 2 / b;", "b;", Tok::text) && has(ts, "<b>x</b> + y / 2", "y", Tok::text),
              "a / where a value could begin opens a regular expression");
        Language rb = mayag::editor::detail::sorted(Language{.name = "Rb", .line_comment = "#", .percent_literals = true, .sigils = true,
                                                             .quote_words = true});
        const LineState words = highlight_line(rb, "x = %w[a [b", {}, none);
        check(words.string == mayag::editor::detail::str_delimited && has(rb, "c] d] + e", "d", Tok::string, words) &&
              has(rb, "c] d] + e", "e", Tok::text, words) && has(rb, "y = n % w", "w", Tok::text) &&
              has(rb, "~r/a b/i + c", "b", Tok::string) && has(rb, "~r/a b/i + c", "c", Tok::text) &&
              has(rb, "x = s/a b/c d/g + e", "d", Tok::string) && has(rb, "x = s/a b/c d/g + e", "e", Tok::text) &&
              has(rb, "$h{s} / k", "k", Tok::text), "delimited literals nest their brackets and take lines");
        const auto& md = language_named("Markdown");
        const LineState fenced = highlight_line(md, "```cpp", {}, none);
        check(fenced.inner != 0 && md.embedded.numbered(fenced.inner) == &cpp && sizeof(LineState) == 8 &&
              has(md, "int x; // c", "int", Tok::type, fenced) && has(md, "int x; // c", "c", Tok::comment, fenced) &&
              highlight_line(md, "/* open", fenced, none).block_comment == 1 &&
              highlight_line(md, "```", highlight_line(md, "/* open", fenced, none), none) == LineState{} &&
              highlight_line(md, "~~~ what", {}, none).inner == 0 && has(md, "int x;", "int", Tok::string, highlight_line(md, "~~~ what", {}, none)),
              "markdown: a fence's code is read as the language it names");
        Language page = mayag::editor::detail::sorted(Language{
            .name = "Page", .markup = true,
            .embedded = {[](std::string_view name) -> std::uint16_t { return name == "javascript" || name == "ts" ? 7 : 0; },
                         [](std::uint16_t number) -> const Language* { return number == 7 ? &language_named("TypeScript") : nullptr; }}});
        const LineState script = highlight_line(page, "<p>a</p><script defer>let a = 1;", {}, none);
        check(script.inner == 7 && has(page, "<p>a</p><script defer>let a = 1;", "let", Tok::keyword) &&
              has(page, "const b = '</p>'; // c </script><i id=x>let</i>", "const", Tok::keyword, script) &&
              has(page, "const b = '</p>'; // c </script><i id=x>let</i>", "</p>", Tok::string, script) &&
              has(page, "const b = '</p>'; // c </script><i id=x>let</i>", "id", Tok::property, script) &&
              has(page, "const b = '</p>'; // c </script><i id=x>let</i>", "let", Tok::text, script) &&
              highlight_line(page, "x </script>", script, none) == LineState{} &&
              highlight_line(page, "<style>a {", {}, none) == LineState{} && highlight_line(page, "<script src=x />", {}, none) == LineState{},
              "markup: a script is read as its language, to its closing tag");

        // what a string holds that is code: `${x}` over lines, "#{x}", f"{x}", "$name"
        const std::string_view tpl = "const s = `one ${two + 3} four ${f(`five ${six}`)} seven` + eight;";
        const LineState tin = highlight_line(ts, "s = `one ${two +", {}, none);
        const LineState tin2 = highlight_line(ts, "  { a: 3 }.a} four", tin, none);
        check(has(ts, tpl, "one", Tok::string) && has(ts, tpl, "two", Tok::text) && has(ts, tpl, "3", Tok::number) &&
              has(ts, tpl, "four", Tok::string) && has(ts, tpl, "five", Tok::string) && has(ts, tpl, "six", Tok::text) &&
              has(ts, tpl, "seven", Tok::string) && has(ts, tpl, "eight", Tok::text) && has(ts, tpl, "${", Tok::special) &&
              highlight_line(ts, tpl, {}, none) == LineState{} && tin != LineState{} && tin.string == 0 &&
              has(ts, "  { a: 3 }.a} four", "3", Tok::number, tin) && has(ts, "  { a: 3 }.a} four", "four", Tok::string, tin) &&
              tin2 != LineState{} && has(ts, "five` + six", "five", Tok::string, tin2) &&
              has(ts, "five` + six", "six", Tok::text, tin2) && highlight_line(ts, "five` + six", tin2, none) == LineState{} &&
              highlight_line(ts, "if (a) { b(`c`); }", {}, none) == LineState{},
              "a template's ${ } is code, however the two nest and whatever lines they take");
        const std::string_view fs = "x = rb'\\d' + f\"{name!r} is {{raw}} {d['key']}\" + rest";
        const LineState ftriple = highlight_line(py, "s = f\"\"\"a {b}", {}, none);
        check(has(py, fs, "rb", Tok::string) && has(py, fs, "name", Tok::text) && has(py, fs, "raw", Tok::string) &&
              has(py, fs, "key", Tok::string) && has(py, fs, " is", Tok::string) && has(py, fs, "rest", Tok::text) &&
              has(py, "buf = 1", "buf", Tok::text) && has(py, "s = \"{x}\"", "x", Tok::string) &&
              ftriple.string == mayag::editor::detail::str_triple_double && ftriple.more == 1 &&
              has(py, "s = f\"\"\"a {b}", "b", Tok::text) && has(py, "c {d} \"\"\" + e", "c", Tok::string, ftriple) &&
              has(py, "c {d} \"\"\" + e", "d", Tok::text, ftriple) && has(py, "c {d} \"\"\" + e", "e", Tok::text, ftriple) &&
              highlight_line(py, "c {d} \"\"\" + e", ftriple, none) == LineState{},
              "python: r, b and f begin a string, and an f-string's { } is code");
        const LineState hdoc = highlight_line(sh, "cat <<EOF", {}, none);
        const LineState hraw = highlight_line(sh, "cat <<'EOF'", {}, none);
        check(has(sh, "echo \"hi $USER in ${HOME}/x\" y", "hi", Tok::string) && has(sh, "echo \"hi $USER in ${HOME}/x\" y", "USER", Tok::special) &&
              has(sh, "echo \"hi $USER in ${HOME}/x\" y", "HOME", Tok::special) && has(sh, "echo \"hi $USER in ${HOME}/x\" y", "/x", Tok::string) &&
              has(sh, "echo 'hi $USER'", "USER", Tok::string) && has(sh, "a $X b", "X", Tok::special, hdoc) &&
              has(sh, "a $X b", "b", Tok::string, hdoc) && has(sh, "a $X b", "X", Tok::string, hraw) &&
              has(sh, "echo \"at $(date +%s) now\" z", "date", Tok::text) && has(sh, "echo \"at $(date +%s) now\" z", "now", Tok::string) &&
              has(sh, "echo \"at $((1 + 2)) now\" z", "now", Tok::string) && has(sh, "echo \"at $((1 + 2)) now\" z", "z", Tok::text),
              "shell: \"$name\" is a variable in a string and in a heredoc, not in '..' nor <<'EOF'");
        Language kt = mayag::editor::detail::sorted(Language{.name = "Kt", .keywords = {"if"}, .line_comment = "//", .triple_quotes = true,
                                                             .heredocs = 3, .interpolation = "${", .interpolating = "\"", .dollar_names = true});
        Language sw = mayag::editor::detail::sorted(Language{.name = "Sw", .line_comment = "//", .interpolation = "\\(", .interpolating = "\""});
        const std::string_view ks = "val s = \"a ${m[\"k\"].n} $z b } c\" + d";
        const LineState two = highlight_line(kt, "f(<<~A, <<~B)", {}, none);
        check(has(kt, ks, "a ", Tok::string) && has(kt, ks, "m[", Tok::text) && has(kt, ks, "k", Tok::string) && has(kt, ks, "n}", Tok::property) &&
              has(kt, ks, "z", Tok::special) && has(kt, ks, "b }", Tok::string) && has(kt, ks, "c", Tok::string) && has(kt, ks, "d", Tok::text) &&
              has(kt, "'${x}'", "x", Tok::string) && has(kt, "\"${unclosed\" + y", "y", Tok::text) &&
              has(sw, "\"a \\(b + 1) c\" + d", "b", Tok::text) && has(sw, "\"a \\(b + 1) c\" + d", "c", Tok::string) &&
              has(sw, "\"a \\(b + 1) c\" + d", "d", Tok::text) &&
              two.string == mayag::editor::detail::str_heredoc && highlight_line(kt, "A", two, none) == two &&
              has(kt, "if", "if", Tok::string, two) && highlight_line(kt, "B", two, none) == LineState{},
              "\"${x}\", \"$x\" and \"\\(x)\" are code in a string; two heredocs on a line end at the second");
        Language lua = mayag::editor::detail::sorted(Language{.name = "Lu", .line_comment = "--", .block_open = "--[[", .block_close = "]]",
                                                              .string_open = "[[", .string_close = "]]", .long_brackets = true});
        const LineState lstr = highlight_line(lua, "x = [==[ a", {}, none);
        const LineState lcom = highlight_line(lua, "y = 1 --[=[ a", {}, none);
        check(has(lua, "x = [==[ a ]] b ]==] + c", "b", Tok::string) && has(lua, "x = [==[ a ]] b ]==] + c", "c", Tok::text) &&
              has(lua, "x = t[u[1]] + [[s]] -- c", "u", Tok::text) && has(lua, "x = t[u[1]] + [[s]] -- c", "s", Tok::string) &&
              has(lua, "x = t[u[1]] + [[s]] -- c", "c", Tok::comment) && lstr.string == mayag::editor::detail::str_long && lstr.more == 2 &&
              has(lua, "b ]] ]=] c ]==] d", "c", Tok::string, lstr) && has(lua, "b ]] ]=] c ]==] d", "d", Tok::text, lstr) &&
              highlight_line(lua, "b ]==] d", lstr, none) == LineState{} && has(lua, "b ]] c ]=] d", "c", Tok::comment, lcom) &&
              has(lua, "b ]] c ]=] d", "d", Tok::text, lcom) && highlight_line(lua, "--[[ a ]] b", {}, none) == LineState{} &&
              highlight_line(lua, "--[[ a", {}, none).string == mayag::editor::detail::str_long,
              "lua: a long bracket closes at its own level, string or comment");
        check(has(rs, "for i in 0..len { }", "len", Tok::text) && has(rs, "for i in 0..len { }", "0", Tok::number) &&
              has(rs, "let x = 1.max(2) + 1.5e-3 + 0x1e+y + 1_000.0f32;", "max", Tok::function) &&
              has(rs, "let x = 1.max(2) + 1.5e-3 + 0x1e+y + 1_000.0f32;", "-3", Tok::number) &&
              has(rs, "let x = 1.max(2) + 1.5e-3 + 0x1e+y + 1_000.0f32;", "y", Tok::text) &&
              has(rs, "let x = 1.max(2) + 1.5e-3 + 0x1e+y + 1_000.0f32;", "f32", Tok::number) &&
              has(cpp, "auto n = 1'000'000 + 1.f + 2.;", "'000'", Tok::number) && has(cpp, "auto n = 1'000'000 + 1.f + 2.;", ".f", Tok::number),
              "a number ends before a range's .. and a method's dot");

        // JSX: an element where a value could begin, its children text, {x} code again
        const auto& tsx = language_named("TSX");
        const std::string_view el = "return <div className=\"x\" on={() => go(1)}>Hello don't {who} <b>bold</b> /usr</div>; let y = 1";
        const LineState open_tag = highlight_line(tsx, "  <Button", {}, none);
        const LineState in_tag = highlight_line(tsx, "    onClick={() => {", open_tag, none);
        const LineState children = highlight_line(tsx, "    }} disabled>", in_tag, none);
        const LineState list = highlight_line(tsx, "  {items.map(item => (", children, none);
        check(has(tsx, el, "div", Tok::keyword) && has(tsx, el, "className", Tok::property) && has(tsx, el, "\"x\"", Tok::string) &&
              has(tsx, el, "go", Tok::function) && has(tsx, el, "Hello", Tok::text) && has(tsx, el, "'t", Tok::text) &&
              has(tsx, el, "who", Tok::text) && has(tsx, el, "bold", Tok::text) && has(tsx, el, "/usr", Tok::text) &&
              has(tsx, el, "let", Tok::keyword) && highlight_line(tsx, el, {}, none) == LineState{} &&
              has(tsx, "a &amp; b & c", "amp", Tok::constant, children) && has(tsx, "a &amp; b & c", "c", Tok::text, children) &&
              has(tsx, "  <Button", "Button", Tok::type) && open_tag != LineState{} && has(tsx, "    onClick={() => {", "onClick", Tok::property, open_tag) &&
              has(tsx, "    }} disabled>", "disabled", Tok::property, in_tag) && has(tsx, "  it's if text", "if", Tok::text, children) &&
              has(tsx, "  it's if text", "'s", Tok::text, children) && has(tsx, "  {items.map(item => (", "map", Tok::function, children) &&
              has(tsx, "    <li key={item.id}>if {item.name}</li>", "key", Tok::property, list) &&
              has(tsx, "    <li key={item.id}>if {item.name}</li>", "if", Tok::text, list) &&
              highlight_line(tsx, "    <li key={item.id}>if {item.name}</li>", list, none) == list &&
              highlight_line(tsx, "  ))}", list, none) == children && highlight_line(tsx, "  </Button>", children, none) == LineState{} &&
              highlight_line(tsx, "  <br/> <>a</>", children, none) == children &&
              highlight_line(tsx, "const f = <T,>(x: T) => x; const g = <T extends U>(x: T) => x;", {}, none) == LineState{} &&
              highlight_line(tsx, "type F = <T>(x: T) => T; if (a < b && c > d) x = new Map<string, Foo>();", {}, none) == LineState{} &&
              highlight_line(tsx, "function pick<T>(x: Array<T>): Promise<T> { return a <b> c; }", {}, none) == LineState{} &&
              highlight_line(ts, "const f = <T>(x: T) => x; const el = <b>x</b>;", {}, none) == LineState{},
              "tsx: an element's attributes, its text and its {code}, over lines; a generic is no element");
    }

    // Incremental cache: an edit far down does not need the top relexed.
    auto e = ed("/*\nx\n*/\nint y;");
    check(e.syntax.state_at(*e.language, e.lines, 2).block_comment == 1, "cache carries state");
    e.set_cursor({0, 0});
    e.delete_forward(); e.delete_forward();
    check(e.syntax.state_at(*e.language, e.lines, 2).block_comment == 0, "and is invalidated by an edit above");

    const auto syms = outline(rs, std::vector<std::string>{"struct Point {", "    x: f32,", "}", "impl Point {",
                                                           "    fn len(&self) -> f32 {", "    }", "}"});
    check(syms.size() == 3 && syms[0].name == "Point" && syms[2].name == "len" && syms[2].depth == 1,
          "outline finds struct, impl and nested fn");
    const auto csyms = outline(cpp, std::vector<std::string>{"int main(int argc, char** argv) {", "    if (x) {",
                                                             "    return foo(1);", "}"});
    check(csyms.size() == 1 && csyms[0].name == "main", "C++ outline finds a function definition, not calls");
    const auto nsyms = outline(cpp, std::vector<std::string>{"namespace hand {", "using namespace mayag;", "struct Fwd;",
                                                             "struct Real {", "};", "}"});
    check(nsyms.size() == 2 && nsyms[0].name == "hand" && nsyms[1].name == "Real",
          "C++ outline skips `using namespace` and forward declarations");
    check(outline(rs, std::vector<std::string>{"struct Unit;"}).size() == 1, "a Rust unit struct is a definition");
    {   // Lines: chunked, shared; must behave exactly like a vector of lines
        std::vector<std::string> model;
        for (int i = 0; i < 3000; ++i) model.push_back("line " + std::to_string(i));
        Lines ls;
        ls.assign(model);
        std::uint32_t seed = 777;
        const auto rnd = [&](std::size_t n) { seed = seed * 1664525u + 1013904223u; return static_cast<std::size_t>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        bool same = true;
        for (int step = 0; step < 3000 && same; ++step) {
            const std::size_t at = rnd(model.size() + 1), count = std::min(rnd(step % 50 == 0 ? 900 : 4), model.size() - std::min(at, model.size()));
            std::vector<std::string> with;
            for (std::size_t k = 0, n = rnd(step % 70 == 0 ? 1200 : 4); k < n; ++k) with.push_back("s" + std::to_string(step) + "." + std::to_string(k));
            model.erase(model.begin() + static_cast<std::ptrdiff_t>(std::min(at, model.size())),
                        model.begin() + static_cast<std::ptrdiff_t>(std::min(at, model.size()) + count));
            model.insert(model.begin() + static_cast<std::ptrdiff_t>(std::min(at, model.size())), with.begin(), with.end());
            if (model.empty()) model.emplace_back();
            ls.replace(at, count, with);
            same = ls.size() == model.size() && ls.to_vector() == model;
        }
        check(same, "Lines matches a vector of lines across 3000 random replaces (inserts, deletes, big and small)");
        bool chunks_ok = ls.chunk_count() >= model.size() / Lines::kMax;
        std::size_t walked = 0;
        for (const auto& l : ls) { chunks_ok = chunks_ok && l == model[walked]; ++walked; }
        check(chunks_ok && walked == model.size(), "...iterates in order, chunks stay bounded");
        const Lines copy = ls;
        ls.replace(0, 1, {"edited"});
        check(copy[0] == model[0] && ls[0] == "edited" && ls.shares_chunk_with(copy, ls.size() - 1) && !ls.shares_chunk_with(copy, 0),
              "a copy keeps its text, and shares every chunk an edit did not touch");
    }
    {   // the outline is kept across edits: it must always equal a fresh one
        auto e2 = ed("");
        e2.language = &cpp;
        std::string text;
        for (int i = 0; i < 300; ++i)
            text += i % 11 == 0 ? "/* block\n" : i % 11 == 3 ? "end */\n" : i % 5 == 0 ? "int f" + std::to_string(i) + "(int x) {\n"
                 : i % 7 == 0 ? "struct S" + std::to_string(i) + " {\n" : "    x += 1;\n";
        e2.set_text(text);
        (void)e2.symbols();
        std::uint32_t seed = 12345;
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<int>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        bool same_all = true;
        const char* bits[] = {"/*", "*/", "\n", "int g(int y) {", "struct T {", "\"", "x", "\n\n", "// c"};
        for (int step = 0; step < 400 && same_all; ++step) {
            const int l = rnd(e2.line_count());
            e2.set_cursor(Pos{l, rnd(e2.line_len(l) + 1)});
            if (rnd(3) == 0 && e2.line_count() > 2) { e2.set_cursor(Pos{l, 0}); e2.set_cursor(Pos{std::min(l + rnd(3), e2.line_count() - 1), 0}, true); e2.backspace(); }
            else e2.paste(bits[rnd(9)]);
            const auto& inc = e2.symbols();
            const auto fresh = outline(cpp, e2.lines, e2.tab_width);
            same_all = inc.size() == fresh.size();
            for (std::size_t k = 0; same_all && k < inc.size(); ++k)
                same_all = inc[k].name == fresh[k].name && inc[k].line == fresh[k].line && inc[k].kind == fresh[k].kind && inc[k].depth == fresh[k].depth;
        }
        check(same_all, "the outline kept across 400 random edits equals one built from scratch");
    }
}

static void test_fuzzy_and_diff() {
    section("fuzzy + diff");
    using namespace mayag::dsl;
    check(fuzzy_match("fsz", "font.size").ok, "subsequence");
    check(!fuzzy_match("zz", "font.size").ok, "no match");
    {   // the allocation-free scorer gives fuzzy_match's answer, hits and all
        std::mt19937 rng(11);
        const char* alpha = "abcAB./_- x";
        bool same = true;
        for (int t = 0; t < 20000 && same; ++t) {
            std::string pat, text;
            for (int k = static_cast<int>(rng() % 5); k > 0; --k) pat += alpha[rng() % 11];
            for (int k = static_cast<int>(rng() % 24); k > 0; --k) text += alpha[rng() % 11];
            if (t == 0) pat = std::string(80, 'a'), text = std::string(100, 'a');   // past the 64-hit buffer
            std::vector<std::uint16_t> hits;
            const auto s = fuzzy_score(pat, text, [&](std::uint16_t p) { hits.push_back(p); });
            const auto m = fuzzy_match(pat, text);
            same = s.has_value() == m.ok && (!m.ok || (*s == m.score && hits == m.positions));
        }
        check(same, "fuzzy_score: fuzzy_match's score and hits, without the list");
    }
    check(fuzzy_match("bm", "buffer_model.cpp").score > fuzzy_match("bm", "abmx.cpp").score,
          "word boundaries outrank mid-word hits");
    const auto fm = fuzzy_match("fs", "font.size");
    check(fm.positions == std::vector<std::uint16_t>({0, 5}), "matched positions prefer the boundary s");
    const auto d = line_diff({"a", "b", "c"}, {"a", "B", "c", "d"});
    const auto st = diff_stats(d);
    check(st.added == 2 && st.removed == 1, "LCS diff counts");
}

// The git gutter: what an open file changed against its base text.
static void test_change_marks() {
    section("change marks");
    using K = GitMark::Kind;
    const std::vector<std::string> base = {"a", "b", "c", "d", "e"};
    const auto marks = [&](std::vector<std::string> now) { return change_marks(base, now); };
    check(marks(base).empty(), "an unchanged file has no marks");
    {
        const auto m = marks({"a", "B", "c", "d", "e"});
        check(m.size() == 1 && m[0].line == 1 && m[0].kind == K::modified, "an edited line is modified");
    }
    {
        const auto m = marks({"a", "b", "x", "y", "c", "d", "e"});
        check(m.size() == 2 && m[0].line == 2 && m[0].kind == K::added && m[1].line == 3 && m[1].kind == K::added, "inserted lines are added");
    }
    {
        const auto m = marks({"a", "d", "e"});
        check(m.size() == 1 && m[0].line == 1 && m[0].kind == K::deleted, "deleted lines mark the line after them");
    }
    {
        const auto m = marks({"a", "b", "c", "d"});
        check(m.size() == 1 && m[0].kind == K::deleted && m[0].line == 3, "...or the last line, deleted at the end");
    }
    {
        const auto m = marks({"a", "B", "B2", "c", "d", "e"});
        check(m.size() == 2 && m[0].kind == K::modified && m[1].kind == K::added, "an edit that grew: modified, then added");
    }
    {
        const auto m = marks({"a", "x", "c", "y", "e"});
        check(m.size() == 2 && m[0].line == 1 && m[1].line == 3 && m[0].kind == K::modified && m[1].kind == K::modified,
              "two edits apart: two marks, the lines between untouched");
    }
    // property: marks never point past the file, and an unchanged copy has none
    std::mt19937 rng(7);
    bool sane = true;
    for (int t = 0; t < 300; ++t) {
        std::vector<std::string> a, b;
        for (int i = 0; i < 40; ++i) a.push_back(std::string(1, static_cast<char>('a' + rng() % 6)));
        b = a;
        for (int e = 0; e < 6; ++e) {
            const auto at = b.empty() ? 0 : rng() % (b.size() + 1);
            switch (rng() % 3) {
                case 0: b.insert(b.begin() + static_cast<long>(at), "Z"); break;
                case 1: if (at < b.size()) b.erase(b.begin() + static_cast<long>(at)); break;
                default: if (at < b.size()) b[at] = "Q"; break;
            }
        }
        for (const auto& g : change_marks(a, b)) sane = sane && g.line >= 0 && g.line < std::max<int>(static_cast<int>(b.size()), 1);
        sane = sane && change_marks(b, b).empty();
    }
    check(sane, "random edits: every mark is on a line of the file, and none for an unchanged one");
    // a big file with one change costs nothing: head/tail trimmed
    std::vector<std::string> big(50000, "same line");
    auto big2 = big;
    big2[25000] = "changed";
    const auto m = change_marks(big, big2);
    check(m.size() == 1 && m[0].line == 25000 && m[0].kind == K::modified, "a 50k-line file with one edit: one mark");
    {   // the gutter's incremental diff: trims carried across edits agree with a fresh diff
        std::mt19937 gen(7);
        bool same = true;
        for (int round = 0; round < 60 && same; ++round) {
            std::string text;
            for (int i = 0; i < 40; ++i) text += "line " + std::to_string(i % 7) + "\n";
            EditorState ed;
            ed.set_text(text);
            const auto base_text = ed.lines.to_vector();
            ChangeCache cache;
            cache.base = line_hashes(base_text);
            cache.update_now(ed.lines, 0, 0);
            std::uint64_t ver = ed.version();
            for (int step = 0; step < 80 && same; ++step) {
                const int l = static_cast<int>(gen() % static_cast<unsigned>(ed.line_count()));
                ed.set_cursor({l, static_cast<int>(gen() % static_cast<unsigned>(ed.line_len(l) + 1))});
                switch (gen() % 7) {
                    case 0: ed.newline(); break;
                    case 1: ed.backspace(); break;
                    case 2: ed.delete_forward(); break;
                    case 3: ed.delete_lines(); break;
                    case 4: ed.duplicate_lines(); break;
                    case 5: ed.undo(); break;
                    default: ed.insert_text(gen() % 2 ? "x" : "ine "); break;
                }
                if (gen() % 3 == 0) continue;   // several edits between two frames
                const auto [head, tail] = ed.lines_untouched_since(ver);
                cache.update_now(ed.lines, head, tail);
                const auto inc = change_marks_hashed(cache.base, cache.now);
                ver = ed.version();
                const auto full = change_marks(base_text, ed.lines);
                same = inc.size() == full.size()
                    && std::equal(inc.begin(), inc.end(), full.begin(), [](const GitMark& p, const GitMark& q) { return p.line == q.line && p.kind == q.kind; });
            }
        }
        check(same, "random edits: the gutter's kept line hashes give the marks a full diff gives");
    }
    {   // a copy of a buffer is a text of its own; a move is the same one
        EditorState a;
        a.set_text("x\n");
        const auto id = a.text_id();
        EditorState b = a;
        check(b.text_id() != id && a.text_id() == id, "a copied buffer counts its versions under a new text id");
        EditorState c = std::move(a);
        check(c.text_id() == id, "...a moved one keeps its id");
    }
}

// Saving: trailing blanks off the given lines, one final newline, one undo step.
static void test_tidy() {
    section("tidy on save");
    {
        auto e = ed("a  \nb\t\nc   ", "Plain text");
        e.set_cursor({0, 0}, false);
        check(e.tidy({0, 2}, true, true) && e.text() == "a\nb\t\nc\n", "only the given lines are trimmed, and a final newline is added");
        e.undo();
        check(e.text() == "a  \nb\t\nc   ", "...in one undo step");
    }
    {
        auto e = ed("x\n\n\n\n", "Plain text");
        e.tidy({}, true, true);
        check(e.text() == "x\n", "extra blank lines at the end collapse to one final newline");
    }
    {
        auto e = ed("done\n", "Plain text");
        check(!e.tidy({0}, true, true) && e.text() == "done\n", "a tidy file is left alone (no undo step, no change)");
    }
    {
        auto e = ed("type here   ", "Plain text");
        e.set_cursor({0, 12}, false);   // the caret in the trailing blanks: you are typing there
        e.tidy({0}, true, false);
        check(e.text() == "type here   ", "a line with the caret in its trailing blanks keeps them");
    }
}

// Smart selection: one structure out at a time, and back.
static void test_expand_selection() {
    section("expand selection");
    auto e = ed("int f(int a) {\n    call(\"hi there\", b);\n}\n");
    e.set_cursor({1, 13}, false);   // inside "hi there", on "there"
    const auto sel = [&] { return e.text_in(e.sels[0].range()); };
    e.expand_selection();
    check(sel() == "there", ("1: the word (" + sel() + ")").c_str());
    e.expand_selection();
    check(sel() == "hi there", ("2: the string's contents (" + sel() + ")").c_str());
    e.expand_selection();
    check(sel() == "\"hi there\"", ("3: the string (" + sel() + ")").c_str());
    e.expand_selection();
    check(sel() == "\"hi there\", b", ("4: inside the call's parentheses (" + sel() + ")").c_str());
    e.expand_selection();
    check(sel() == "(\"hi there\", b)", ("5: with them (" + sel() + ")").c_str());
    e.expand_selection();
    check(sel().find("call(") != std::string::npos && sel().front() == '\n', ("6: inside the braces (" + sel() + ")").c_str());
    e.shrink_selection();
    e.shrink_selection();
    check(sel() == "\"hi there\", b", "shrink walks back the same steps");
}

// Soft wrap: rows of a long line, words kept whole, the caret walks rows.
static void test_soft_wrap() {
    section("soft wrap");
    auto e = ed("short\nthe quick brown fox jumps over the lazy dog\nend", "Plain text");
    e.soft_wrap = true;
    e.metrics.wrap_cols = 16;
    const auto wp = e.wrap_points(1, 16);
    check(wp.size() == 2 && wp[0] == 16 && wp[1] == 31, "a 43-column line at 16 wraps at word starts (16 'fox', 31 'the'): got " + [&] { std::string s; for (int x : wp) s += std::to_string(x) + " "; return s; }());
    const auto& v = e.visual_lines();
    check(v.size() == 5 && v[1] == 1 && v[2] == 1 && v[3] == 1 && v[4] == 2, "each wrapped row is a visual row of its line");
    check(e.row_of({1, 20}) == 2 && e.col_in_row({1, 20}) == 4, "a position knows its row and its column in it");
    e.set_cursor({1, 4}, false);   // on "quick"
    e.move_vertical(1, false);
    check(e.cursor().line == 1 && e.row_of(e.cursor()) == 2 && e.col_in_row(e.cursor()) == 4, "down walks to the next ROW of the same line, same column");
    e.move_vertical(1, false);
    e.move_vertical(1, false);
    check(e.cursor().line == 2, "...and on to the next line after its last row");
    auto plain = ed("x\ny", "Plain text");
    check(plain.visual_lines().size() == 2 && plain.wrap_now() == 0, "wrap off: one row per line, as before");
    check(e.wrap_points(0, 16).empty(), "a short line never wraps");
}

int main() {
    test_basic_editing();
    test_words_and_lines();
    test_multicursor();
    test_undo();
    test_folding();
    test_find();
    test_brackets();
    test_syntax();
    test_fuzzy_and_diff();
    test_change_marks();
    test_tidy();
    test_expand_selection();
    test_soft_wrap();
    std::printf("%s  %d checks, %d failures\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
