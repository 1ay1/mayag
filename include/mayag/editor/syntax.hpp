#pragma once
// mayag::editor syntax — fast, incremental, table-driven highlighting
//
// A code editor highlights on every keystroke, so this is a single-pass lexer
// per line with a tiny carried state (am I inside a block comment, or a
// string that runs across lines?). That state is cached per line, so an edit
// on line 900 relexes from line 900 down to the first line whose state comes
// out unchanged, and never touches the 899 lines above it.
//
// It is NOT a parser. Tree-sitter-grade structure (scopes, real symbol
// kinds) is a different tool; this is the layer that makes code readable at
// once and costs microseconds per line. Heuristics on top of the lexer do
// most of what readers actually notice: `name(` is a function, `.name` is a
// property, `Name` is a type, `NAME` is a constant.

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mayag::editor {

/// What a run of characters is. The colour of each is the theme's business.
enum class Tok : std::uint8_t {
    text, keyword, type, function, number, string, comment, op, punct,
    constant, macro, property, special, heading, count
};
inline constexpr std::size_t kTokCount = static_cast<std::size_t>(Tok::count);

/// One highlighted run: bytes [start, end) of the line.
struct Span {
    std::uint32_t start = 0, end = 0;
    Tok kind = Tok::text;
};

/// What carries from one line to the next: eight bytes a line.
struct LineState {
    std::uint8_t block_comment = 0;   ///< inside /* ... */ (or the language's block): how deep, where they nest
    std::uint8_t string : 4 = 0;      ///< inside a multi-line string: the delimiter id (detail::Str)
    std::uint8_t fence : 2 = 0;       ///< markdown: inside a ``` fence (2: a ~~~ one)
    std::uint8_t tag : 2 = 0;         ///< markup: inside a <tag ...> (2: <script ...>, 3: <style ...>)
    std::uint8_t more = 0;            ///< the block comment is the second kind; the raw string closes with this many #;
                                      ///< the heredoc's flags; what closes the %w[ literal; the [==[ string's level;
                                      ///< the """ string is an f"""
    std::uint8_t inner = 0;           ///< the language of the ```fence or <script> this line is in (Embedded's number):
                                      ///< the rest is ITS state
    std::uint32_t hash = 0;           ///< the heredoc's or R"x( string's terminator, hashed; how deep the %w[ literal is;
                                      ///< what a line of templates and JSX is inside of (detail::Mode)
    friend constexpr bool operator==(LineState, LineState) = default;
};

struct Language;

/// The languages a ```fence, a <script> ("javascript") and a <style> ("css") hold.
/// A line's state carries a language as a number (1 to 255): a byte a line, where a pointer is eight.
struct Embedded {
    std::uint16_t (*named)(std::string_view name) = nullptr;       ///< a language's number; 0: none of that name
    const Language* (*numbered)(std::uint16_t number) = nullptr;   ///< the language of a number
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return named && numbered; }
};

/// Identifier -> token kind, open-addressed. Built once per language by
/// detail::sorted(); the lexer asks it about every identifier on every line.
class WordTable {
  public:
    void add(std::string_view w, Tok k) {
        if (slots_.empty()) slots_.resize(64);
        if ((count_ + 1) * 2 > slots_.size()) grow();
        put(w, k);
    }
    [[nodiscard]] bool built() const noexcept { return !slots_.empty(); }
    /// Tok::text when `w` isn't a listed word.
    [[nodiscard]] Tok find(std::string_view w) const noexcept {
        if (w.size() > 24) return Tok::text;
        const std::size_t mask = slots_.size() - 1;
        for (std::size_t i = hash(w) & mask;; i = (i + 1) & mask) {
            const Slot& s = slots_[i];
            if (s.word.empty()) return Tok::text;
            if (s.word == w) return s.kind;
        }
    }

  private:
    struct Slot { std::string_view word; Tok kind = Tok::text; };
    static std::size_t hash(std::string_view w) noexcept {
        std::size_t h = 0x811c9dc5u ^ w.size();
        for (unsigned char c : w) h = (h ^ c) * 0x01000193u;
        return h ^ (h >> 15);
    }
    void put(std::string_view w, Tok k) {
        const std::size_t mask = slots_.size() - 1;
        for (std::size_t i = hash(w) & mask;; i = (i + 1) & mask) {
            if (slots_[i].word.empty()) { slots_[i] = {w, k}; ++count_; return; }
            if (slots_[i].word == w) return;   // first listing wins
        }
    }
    void grow() {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(old.size() * 2, Slot{});
        count_ = 0;
        for (const Slot& s : old) if (!s.word.empty()) put(s.word, s.kind);
    }
    std::vector<Slot> slots_;
    std::size_t       count_ = 0;
};

/// A language, as data. Adding one is filling in this struct.
struct Language {
    std::string_view              name{};
    std::vector<std::string_view> extensions{};
    std::vector<std::string_view> keywords{}, types{}, constants{}, specials{};
    std::string_view              line_comment{};
    std::string_view              block_open{}, block_close{};
    std::string_view              quotes = "\"'";
    bool hash_preproc     = false;   ///< C/C++ `#include`
    bool hash_attributes  = false;   ///< Rust `#[derive(..)]`
    bool at_decorators    = false;   ///< Python/TS `@decorator`
    bool triple_quotes    = false;   ///< Python """ docstrings """
    bool backtick_strings = false;   ///< JS template / Go raw strings, multi-line
    bool lifetimes        = false;   ///< Rust 'a
    bool bang_macros      = false;   ///< Rust println!
    bool capitalized_types = true;
    bool string_keys      = false;   ///< JSON: "key": is a property
    bool ini_like         = false;   ///< TOML: [section], key =
    bool markdown         = false;
    bool dollar_vars      = false;   ///< shell $VAR
    bool comment_leads    = false;   ///< line_comment is one only where it begins its line (Vim's \", COBOL's *)
    std::string_view line_comment2{};   ///< a second way to begin a comment (PHP's #, HCL's //)
    std::string_view word_chars{};      ///< what a name goes on with besides letters, digits and _ (Lisp's -, Ruby's ?)
    bool nocase           = false;   ///< SELECT is select: the words are listed in lower case
    bool colon_atoms      = false;   ///< Ruby, Elixir, Clojure :name
    bool char_ticks       = false;   ///< ' writes a character ('a', '\n'), never a string: x' is a name (Haskell, OCaml)
    bool nested_comments  = false;   ///< a block comment inside a block comment (Haskell, OCaml, Swift)
    bool def_names        = false;   ///< the name after def/fn is a function, after class/struct a type, whatever follows it
    bool key_colon        = false;   ///< CSS: `name:` in a declaration is a property
    bool paren_heads      = false;   ///< Lisp: the name after ( is what is called
    bool markup           = false;   ///< HTML, XML: <tag attribute="value">
    bool backslash_names  = false;   ///< TeX \name
    std::string_view string_open{}, string_close{};   ///< a string of many lines (Lua's [[ ]], Nix's '' '')
    bool juxtaposed       = false;   ///< a function stands before its argument: `f (x)` names no call, `f(x)` does (Haskell, OCaml)
    bool members          = true;    ///< a.b: b is a property (not in a file of commands, where main.cpp is a file's name)
    bool pod              = false;   ///< Perl: a line that begins =word begins documentation, to the line that begins =cut
    std::string_view line_string{};     ///< what makes the rest of its line a string (Zig's \\)
    std::string_view block_open2{}, block_close2{};   ///< a second block comment, which nests (D's /+ +/)
    bool paren_vars       = false;   ///< Make: $(NAME) is a variable, as $@ and $< are
    bool selectors        = false;   ///< CSS: .class, #id and :hover before the { are the rule's selector
    bool hash_names       = false;   ///< Typst: #let, #f(x)
    bool equals_headings  = false;   ///< Typst: = Title
    bool raw_strings      = false;   ///< Rust r"..." and r#"..."#: nothing escaped, of many lines
    bool paren_raw_strings = false;  ///< C++ R"x(...)x"
    std::uint8_t heredocs = 0;       ///< 1: <<EOF, << 'EOF', <<-EOF (shell); 2: <<<EOF (PHP); 3: <<EOF, <<~EOF, <<"EOF" (Ruby, Perl)
    bool slash_regex      = false;   ///< /re/flags, where a value could begin (JS, Ruby, Perl)
    bool percent_literals = false;   ///< Ruby %w[a b], %i[a b], %q(..), %r{..}
    bool sigils           = false;   ///< Elixir ~r/../i, ~w[a b], ~s(..)
    bool quote_words      = false;   ///< Perl q{..}, qq(..), qw(a b), m/../, s/a/b/g, tr/a/b/
    std::string_view interpolation{};   ///< what begins an expression in a string: "${" (JS, Kotlin), "#{" (Ruby), "\\(" (Swift)
    std::string_view interpolating{};   ///< the quotes whose strings hold one: "`" (JS), "\"" (Kotlin). With backtick_strings
                                        ///< and "`" the templates nest, over lines (and LineState::hash is theirs: such a
                                        ///< language has no heredoc, no R"x(, no %w[)
    bool dollar_names     = false;   ///< "$name" in such a string (Kotlin, Dart, PHP, shell)
    std::string_view string_prefixes{}; ///< what a string may begin with: Python's r"..", b'..', f"{x}"; C#'s $"{x}", @".."
    bool long_brackets    = false;   ///< Lua [==[ ... ]==] and --[==[ ... ]==], of any level
    bool hash_strings     = false;   ///< Swift #"as written: \(x) is text"#, with any count of #
    bool jsx              = false;   ///< <Tag attr={x}>text {y}</Tag> where a value could begin
    Embedded embedded{};             ///< what a ```fence, a <script> and a <style> are read as (none: as a string, as text)

    /// keywords/constants/types/specials hashed, in that priority. Filled by
    /// detail::sorted(); a hand-built Language without it still works.
    WordTable words{};
};

namespace detail {

[[nodiscard]] constexpr bool ident_start(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}
[[nodiscard]] constexpr bool ident_char(unsigned char c) noexcept {
    return ident_start(c) || (c >= '0' && c <= '9');
}
[[nodiscard]] constexpr bool digit(unsigned char c) noexcept { return c >= '0' && c <= '9'; }
[[nodiscard]] constexpr bool letter(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

/// LineState::string: which string of many lines the line is in.
enum Str : std::uint8_t { str_none, str_triple_double, str_triple_single, str_backtick, str_long, str_raw, str_heredoc,
                          str_paren_raw, str_delimited };

/// LineState::hash where templates and JSX nest: what the line is inside of, four bits each, the innermost lowest.
/// 1..7: a { } of code, that many deep (the { of `${` or of JSX's {x} counted); 8..12: the children of JSX elements,
/// one to five deep; 13: a JSX <tag, to its >; 14: a `template`. None: code.
enum Mode : std::uint32_t { mode_code = 0, mode_brace = 1, mode_brace_last = 7, mode_element = 8, mode_element_last = 12,
                            mode_tag = 13, mode_template = 14 };
[[nodiscard]] constexpr std::uint32_t mode_of(std::uint32_t stack) noexcept { return stack & 15u; }
constexpr void mode_push(std::uint32_t& stack, std::uint32_t mode) noexcept { stack = (stack << 4) | mode; }
constexpr void mode_pop(std::uint32_t& stack) noexcept { stack >>= 4; }
constexpr void brace_open(std::uint32_t& stack) noexcept {
    const std::uint32_t top = mode_of(stack);
    if (top >= mode_brace && top < mode_brace_last) ++stack;
    else mode_push(stack, mode_brace);
}
constexpr void brace_close(std::uint32_t& stack) noexcept {
    const std::uint32_t top = mode_of(stack);
    if (top > mode_brace && top <= mode_brace_last) --stack;
    else if (top == mode_brace) mode_pop(stack);
}
constexpr void element_open(std::uint32_t& stack) noexcept {
    const std::uint32_t top = mode_of(stack);
    if (top >= mode_element && top < mode_element_last) ++stack;
    else mode_push(stack, mode_element);
}
constexpr void element_close(std::uint32_t& stack) noexcept {
    const std::uint32_t top = mode_of(stack);
    if (top > mode_element && top <= mode_element_last) --stack;
    else if (top == mode_element) mode_pop(stack);
}

/// A terminator as LineState::hash carries it.
[[nodiscard]] constexpr std::uint32_t word_hash(std::string_view w) noexcept {
    std::uint32_t h = 0x811c9dc5u;
    for (unsigned char c : w) h = (h ^ c) * 0x01000193u;
    return h;
}

/// What closes a literal that `open` opens: ) for (, the same character for / and |.
[[nodiscard]] constexpr char literal_closer(char open) noexcept {
    return open == '(' ? ')' : open == '[' ? ']' : open == '{' ? '}' : open == '<' ? '>' : open;
}

/// Past the `close` that ends a delimited literal `depth` deep at `from` (brackets
/// nest, a backslash escapes), or npos when the line ends inside it.
[[nodiscard]] constexpr std::size_t delimited_end(std::string_view s, std::size_t from, char close, std::uint32_t& depth) noexcept {
    const char open = close == ')' ? '(' : close == ']' ? '[' : close == '}' ? '{' : close == '>' ? '<' : '\0';
    for (std::size_t j = from; j < s.size(); ++j) {
        if (s[j] == '\\') { ++j; continue; }
        if (open != '\0' && s[j] == open) ++depth;
        else if (s[j] == close && --depth == 0) return j + 1;
    }
    return std::string_view::npos;
}

/// Past the / that ends the regular expression whose body begins at `from`
/// (a / in a [class] is the class's), or npos: it is no regular expression.
[[nodiscard]] constexpr std::size_t regex_end(std::string_view s, std::size_t from) noexcept {
    bool in_class = false;
    for (std::size_t j = from; j < s.size(); ++j) {
        if (s[j] == '\\') { ++j; continue; }
        if (s[j] == '[') in_class = true;
        else if (s[j] == ']') in_class = false;
        else if (s[j] == '/' && !in_class) return j + 1;
    }
    return std::string_view::npos;
}

[[nodiscard]] inline bool in(const std::vector<std::string_view>& sorted, std::string_view w) {
    return std::binary_search(sorted.begin(), sorted.end(), w);
}

inline Language sorted(Language l) {
    for (auto* v : {&l.keywords, &l.types, &l.constants, &l.specials}) std::sort(v->begin(), v->end());
    l.words = {};
    for (auto w : l.keywords)  l.words.add(w, Tok::keyword);
    for (auto w : l.constants) l.words.add(w, Tok::constant);
    for (auto w : l.types)     l.words.add(w, Tok::type);
    for (auto w : l.specials)  l.words.add(w, Tok::special);
    return l;
}

/// The listed kind of `w` (keyword, constant, type, special), or Tok::text.
[[nodiscard]] inline Tok classify(const Language& lang, std::string_view w) {
    if (lang.nocase) {
        std::array<char, 24> low{};
        if (w.size() > low.size() || !lang.words.built()) return Tok::text;
        for (std::size_t i = 0; i < w.size(); ++i) low[i] = (w[i] >= 'A' && w[i] <= 'Z') ? static_cast<char>(w[i] + 32) : w[i];
        return lang.words.find(std::string_view{low.data(), w.size()});
    }
    if (lang.words.built()) return lang.words.find(w);
    if (in(lang.keywords, w)) return Tok::keyword;
    if (in(lang.constants, w)) return Tok::constant;
    if (in(lang.types, w)) return Tok::type;
    if (in(lang.specials, w)) return Tok::special;
    return Tok::text;
}

/// What the name after keyword `w` is: 1 a function (def, proc), 2 a type (class, struct), 0 neither.
/// (Not fn and fun: `fn x -> x` is a function with no name, and a named one has its bracket.)
[[nodiscard]] constexpr int introduces(std::string_view w) noexcept {
    constexpr std::string_view fns[] = {"def", "defp", "defn", "defn-", "defmacro", "defmacrop", "func", "function", "proc",
                                        "sub", "method", "macro", "defun", "defmethod", "iterator", "template", "procedure",
                                        "converter", "defgeneric", "defguard", "defdelegate", "defmulti", "theorem", "lemma",
                                        "abbrev"};
    constexpr std::string_view types[] = {"class", "struct", "enum", "interface", "trait", "module", "protocol", "record",
                                          "union", "type", "typealias", "newtype", "namespace", "extends", "implements",
                                          "defmodule", "defprotocol", "defimpl", "defrecord", "deftype", "object", "contract",
                                          "library", "message", "service", "table", "typedef", "extension", "actor", "instanceof",
                                          "inductive", "structure"};
    for (auto f : fns) if (f == w) return 1;
    for (auto t : types) if (t == w) return 2;
    return 0;
}

inline std::uint16_t fenced_language(std::string_view name);
inline const Language* fenced_language_numbered(std::uint16_t number);

/// A language's number as a line's state carries it (none past 255).
[[nodiscard]] constexpr std::uint8_t inner_number(std::uint16_t number) noexcept {
    return number > 255 ? std::uint8_t{0} : static_cast<std::uint8_t>(number);
}

}  // namespace detail

/// Every built-in language. Stable addresses: callers keep `const Language*`.
[[nodiscard]] inline const std::vector<Language>& languages() {
    static const std::vector<Language> all = [] {
        using detail::sorted;
        std::vector<Language> v;
        v.push_back(sorted(Language{
            .name = "C++",
            .extensions = {"cpp", "cc", "cxx", "hpp", "hh", "hxx", "h", "c", "ipp", "inl", "mm", "m"},
            .keywords = {"alignas", "alignof", "auto", "break", "case", "catch", "class", "co_await",
                         "co_return", "co_yield", "concept", "const", "consteval", "constexpr",
                         "constinit", "const_cast", "continue", "decltype", "default", "delete", "do",
                         "dynamic_cast", "else", "enum", "explicit", "export", "extern", "final",
                         "for", "friend", "goto", "if", "import", "inline", "module", "mutable",
                         "namespace", "new", "noexcept", "operator", "override", "private",
                         "protected", "public", "reinterpret_cast", "requires", "return", "sizeof",
                         "static", "static_assert", "static_cast", "struct", "switch", "template",
                         "thread_local", "throw", "try", "typedef", "typeid", "typename", "union",
                         "using", "virtual", "volatile", "while"},
            .types = {"bool", "char", "char8_t", "char16_t", "char32_t", "double", "float", "int",
                      "long", "short", "signed", "unsigned", "void", "wchar_t", "size_t", "ssize_t",
                      "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t", "uint32_t",
                      "uint64_t", "ptrdiff_t", "nullptr_t", "string", "string_view", "vector",
                      "array", "span", "optional", "variant", "map", "set", "unordered_map",
                      "unique_ptr", "shared_ptr", "function", "pair", "tuple"},
            .constants = {"true", "false", "nullptr", "NULL"},
            .specials = {"this", "std"},
            .line_comment = "//", .block_open = "/*", .block_close = "*/",
            .hash_preproc = true, .def_names = true, .paren_raw_strings = true}));
        v.push_back(sorted(Language{
            .name = "Rust",
            .extensions = {"rs"},
            .keywords = {"as", "async", "await", "break", "const", "continue", "crate", "dyn",
                         "else", "enum", "extern", "fn", "for", "if", "impl", "in", "let", "loop",
                         "match", "mod", "move", "mut", "pub", "ref", "return", "static", "struct",
                         "super", "trait", "type", "unsafe", "use", "where", "while", "yield"},
            .types = {"bool", "char", "f32", "f64", "i8", "i16", "i32", "i64", "i128", "isize",
                      "str", "u8", "u16", "u32", "u64", "u128", "usize", "String", "Vec", "Option",
                      "Result", "Box", "Rc", "Arc", "HashMap", "HashSet"},
            .constants = {"true", "false", "None", "Some", "Ok", "Err"},
            .specials = {"self", "Self"},
            .line_comment = "//", .block_open = "/*", .block_close = "*/",
            .quotes = "\"", .hash_attributes = true, .lifetimes = true, .bang_macros = true, .raw_strings = true}));
        v.push_back(sorted(Language{
            .name = "Python",
            .extensions = {"py", "pyi", "pyw"},
            .keywords = {"and", "as", "assert", "async", "await", "break", "class", "continue", "def",
                         "del", "elif", "else", "except", "finally", "for", "from", "global", "if",
                         "import", "in", "is", "lambda", "match", "case", "nonlocal", "not", "or",
                         "pass", "raise", "return", "try", "while", "with", "yield"},
            .types = {"int", "float", "str", "bytes", "bool", "list", "dict", "set", "tuple",
                      "object", "type", "Exception"},
            .constants = {"True", "False", "None"},
            .specials = {"self", "cls", "print", "len", "range", "super"},
            .line_comment = "#", .at_decorators = true, .triple_quotes = true, .def_names = true,
            .string_prefixes = "rRbBuUfF"}));
        Language ts = sorted(Language{
            .name = "TypeScript",
            .extensions = {"ts", "js", "mjs", "cjs", "mts", "cts"},
            .keywords = {"abstract", "as", "async", "await", "break", "case", "catch", "class",
                         "const", "continue", "debugger", "declare", "default", "delete", "do",
                         "else", "enum", "export", "extends", "finally", "for", "from", "function",
                         "get", "if", "implements", "import", "in", "instanceof", "interface", "is",
                         "keyof", "let", "namespace", "new", "of", "private", "protected",
                         "public", "readonly", "return", "set", "static", "switch", "throw", "try",
                         "type", "typeof", "var", "void", "while", "with", "yield"},
            .types = {"any", "boolean", "never", "number", "object", "string", "symbol", "unknown",
                      "bigint", "Array", "Promise", "Record", "Map", "Set"},
            .constants = {"true", "false", "null", "undefined", "NaN", "Infinity"},
            .specials = {"this", "super", "console", "window", "document"},
            .line_comment = "//", .block_open = "/*", .block_close = "*/",
            .quotes = "\"'`", .at_decorators = true, .backtick_strings = true, .def_names = true, .slash_regex = true,
            .interpolation = "${", .interpolating = "`"});
        v.push_back(ts);
        ts.name = "TSX";   // (a file of its own kind: in a .ts `<T>(x: T) => x` is no element)
        ts.extensions = {"tsx", "jsx"};
        ts.jsx = true;
        v.push_back(std::move(ts));
        v.push_back(sorted(Language{
            .name = "Go",
            .extensions = {"go"},
            .keywords = {"break", "case", "chan", "const", "continue", "default", "defer", "else",
                         "fallthrough", "for", "func", "go", "goto", "if", "import", "interface",
                         "map", "package", "range", "return", "select", "struct", "switch", "type",
                         "var"},
            .types = {"bool", "byte", "complex64", "complex128", "error", "float32", "float64",
                      "int", "int8", "int16", "int32", "int64", "rune", "string", "uint", "uint8",
                      "uint16", "uint32", "uint64", "uintptr", "any"},
            .constants = {"true", "false", "nil", "iota"},
            .specials = {"make", "new", "len", "cap", "append", "panic"},
            .line_comment = "//", .block_open = "/*", .block_close = "*/",
            .quotes = "\"'`", .backtick_strings = true, .capitalized_types = false, .def_names = true}));
        v.push_back(sorted(Language{
            .name = "JSON", .extensions = {"json", "jsonc", "json5"},
            .constants = {"true", "false", "null"},
            .line_comment = "//", .quotes = "\"", .capitalized_types = false, .string_keys = true}));
        v.push_back(sorted(Language{
            .name = "TOML", .extensions = {"toml"},
            .constants = {"true", "false"},
            .line_comment = "#", .quotes = "\"'", .capitalized_types = false, .ini_like = true}));
        v.push_back(sorted(Language{
            .name = "Shell", .extensions = {"sh", "bash", "zsh", "fish"},
            .keywords = {"if", "then", "else", "elif", "fi", "for", "while", "until", "do", "done",
                         "case", "esac", "in", "function", "return", "local", "export", "readonly"},
            .specials = {"echo", "cd", "exit", "set", "source", "printf", "test"},
            .line_comment = "#", .capitalized_types = false, .dollar_vars = true, .juxtaposed = true, .members = false,
            .heredocs = 1, .interpolation = "${", .interpolating = "\"", .dollar_names = true}));
        v.push_back(sorted(Language{
            .name = "Markdown", .extensions = {"md", "markdown"},
            .quotes = "", .capitalized_types = false, .markdown = true,
            .embedded = {&detail::fenced_language, &detail::fenced_language_numbered}}));
        // what you edit on a server: config of every dialect
        v.push_back(sorted(Language{
            .name = "YAML", .extensions = {"yml", "yaml"},
            .constants = {"true", "false", "null", "yes", "no", "on", "off", "True", "False", "~"},
            .line_comment = "#", .quotes = "\"'", .capitalized_types = false, .ini_like = true}));
        v.push_back(sorted(Language{
            .name = "Config",
            .extensions = {"conf", "cfg", "ini", "cnf", "env", "properties", "service", "socket", "timer",
                           "mount", "target", "desktop", "gitconfig", "editorconfig", ".env", "config",
                           "sshd_config", "ssh_config", "hosts", "fstab", "crontab"},
            .constants = {"true", "false", "yes", "no", "on", "off"},
            .line_comment = "#", .quotes = "\"'", .capitalized_types = false, .ini_like = true}));
        v.push_back(sorted(Language{
            .name = "Dockerfile", .extensions = {"Dockerfile", "Containerfile", "dockerfile"},
            .keywords = {"FROM", "RUN", "CMD", "LABEL", "EXPOSE", "ENV", "ADD", "COPY", "ENTRYPOINT",
                         "VOLUME", "USER", "WORKDIR", "ARG", "ONBUILD", "STOPSIGNAL", "HEALTHCHECK",
                         "SHELL", "AS"},
            .line_comment = "#", .quotes = "\"'", .capitalized_types = false, .dollar_vars = true, .members = false}));
        v.push_back(sorted(Language{
            .name = "Makefile", .extensions = {"Makefile", "makefile", "GNUmakefile", "mk", "mak"},
            .keywords = {"ifeq", "ifneq", "ifdef", "ifndef", "else", "endif", "include", "define",
                         "endef", "export", "override", "PHONY"},
            .line_comment = "#", .quotes = "\"'", .capitalized_types = false, .dollar_vars = true, .members = false,
            .paren_vars = true}));
        v.push_back(sorted(Language{
            .name = "CMake", .extensions = {"cmake", "CMakeLists.txt"},
            .keywords = {"if", "elseif", "else", "endif", "foreach", "endforeach", "while", "endwhile",
                         "function", "endfunction", "macro", "endmacro", "return"},
            .constants = {"ON", "OFF", "TRUE", "FALSE", "YES", "NO", "PUBLIC", "PRIVATE", "INTERFACE"},
            .line_comment = "#", .block_open = "#[[", .block_close = "]]", .quotes = "\"", .capitalized_types = false,
            .dollar_vars = true, .members = false}));
        v.push_back(sorted(Language{.name = "Plain Text", .extensions = {"txt"}, .quotes = "",
                                    .capitalized_types = false}));
        return v;
    }();
    return all;
}

/// The language for a file name, or Plain Text. The whole name wins over the
/// extension (`CMakeLists.txt`, `Dockerfile`, `.env`), then the extension.
[[nodiscard]] inline const Language& language_for(std::string_view path) {
    const auto& all = languages();
    const auto slash = path.find_last_of("/\\");
    const std::string_view base = slash == std::string_view::npos ? path : path.substr(slash + 1);
    for (const auto& l : all)
        for (auto e : l.extensions)
            if (e == base) return l;
    const auto dot = base.rfind('.');
    const std::string_view ext = dot == std::string_view::npos ? std::string_view{} : base.substr(dot + 1);
    if (!ext.empty())
        for (const auto& l : all)
            for (auto e : l.extensions)
                if (e == ext) return l;
    // Dockerfile.dev, Makefile.inc
    const std::string_view stem = dot == std::string_view::npos ? base : base.substr(0, dot);
    for (const auto& l : all)
        for (auto e : l.extensions)
            if (e.size() > 4 && e == stem) return l;
    return all.back();
}
[[nodiscard]] inline const Language& language_named(std::string_view name) {
    for (const auto& l : languages()) if (l.name == name) return l;
    return languages().back();
}

/// The built-in language a ```fence names: by its name in any case (```Rust),
/// or by a file ending (```cpp, ```py, ```sh). Its place in languages(), from 1.
inline std::uint16_t detail::fenced_language(std::string_view name) {
    if (name == "javascript" || name == "typescript") name = "ts";
    else if (name == "bash" || name == "zsh" || name == "console") name = "sh";
    else if (name == "c++") name = "cpp";
    else if (name == "python") name = "py";
    else if (name == "rust") name = "rs";
    const auto& all = languages();
    for (std::size_t k = 0; k < all.size(); ++k) {
        const Language& l = all[k];
        if (l.markdown || l.name == "Plain Text") continue;
        if (std::find(l.extensions.begin(), l.extensions.end(), name) != l.extensions.end()) return static_cast<std::uint16_t>(k + 1);
        if (l.name.size() == name.size() &&
            std::equal(name.begin(), name.end(), l.name.begin(), [](char a, char b) { return (a | 0x20) == (b | 0x20); }))
            return static_cast<std::uint16_t>(k + 1);
    }
    return 0;
}
inline const Language* detail::fenced_language_numbered(std::uint16_t number) {
    const auto& all = languages();
    return number >= 1 && number <= all.size() ? &all[number - 1u] : nullptr;
}

/// Highlight one line. Appends spans (whitespace is not emitted) and returns
/// the state the next line starts in. `nested`: the line is another
/// language's fenced block or <script>, and embeds nothing itself.
inline LineState highlight_line(const Language& lang, std::string_view s, LineState st,
                                std::vector<Span>& out, bool nested = false) {
    using namespace detail;
    const std::size_t n = s.size();
    std::size_t i = 0;
    const auto emit = [&](std::size_t a, std::size_t b, Tok k) {
        if (b > a) out.push_back(Span{static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b), k});
    };
    const auto starts = [&](std::size_t at, std::string_view w) {
        return !w.empty() && at + w.size() <= n && s.substr(at, w.size()) == w;
    };
    const auto next_non_space = [&](std::size_t at) {
        while (at < n && (s[at] == ' ' || s[at] == '\t')) ++at;
        return at < n ? s[at] : '\0';
    };
    // Whether what is at `at` follows a `.` (a member's name), not the `...` of a spread or the `..` of a range.
    const auto after_dot = [&](std::size_t at) {
        while (at > 0 && (s[at - 1] == ' ' || s[at - 1] == '\t')) --at;
        return at > 0 && s[at - 1] == '.' && !(at > 1 && s[at - 2] == '.');
    };
    // s[from, to) in the language this line is inside of, whose state `st` carries.
    const auto lex_inner = [&](std::size_t from, std::size_t to) {
        const std::uint8_t number = st.inner;
        const Language* inner = lang.embedded.numbered(number);
        const unsigned fence = st.fence;
        const std::size_t first = out.size();
        if (!inner) { emit(from, to, lang.markdown ? Tok::string : Tok::text); return; }
        st.inner = 0;
        st.fence = 0;
        st = highlight_line(*inner, s.substr(from, to - from), st, out, true);
        for (std::size_t k = first; k < out.size(); ++k) {
            out[k].start += static_cast<std::uint32_t>(from);
            out[k].end += static_cast<std::uint32_t>(from);
        }
        st.inner = number;
        st.fence = fence & 3u;
    };

    // ── markdown is line-structured, not token-structured ───────────────
    if (lang.markdown) {
        std::size_t lead = 0;
        while (lead < n && s[lead] == ' ') ++lead;
        const unsigned fence = starts(lead, "```") ? 1 : starts(lead, "~~~") ? 2 : 0;
        if (fence && (!st.fence || st.fence == fence)) {
            emit(lead, n, Tok::string);
            if (st.fence) return LineState{};   // (whatever the fenced language was in ends with the fence)
            st.fence = fence & 3u;
            std::size_t a = lead + 3;           // ```cpp, ``` rust,ignore, ```{.python}
            while (a < n && (s[a] == '`' || s[a] == '~' || s[a] == ' ' || s[a] == '{' || s[a] == '.')) ++a;
            std::size_t b = a;
            while (b < n && std::string_view{" ,:{}"}.find(s[b]) == std::string_view::npos) ++b;
            st.inner = lang.embedded && !nested && b > a ? inner_number(lang.embedded.named(s.substr(a, b - a))) : std::uint8_t{0};
            return st;
        }
        if (st.fence) {
            if (st.inner) lex_inner(0, n);
            else emit(0, n, Tok::string);
            return st;
        }
        if (lead < n && s[lead] == '#') { emit(lead, n, Tok::heading); return st; }
        if (lead < n && s[lead] == '>') { emit(lead, n, Tok::comment); return st; }
        if (lead + 1 < n && (s[lead] == '-' || s[lead] == '*' || s[lead] == '+') && s[lead + 1] == ' ') {
            emit(lead, lead + 1, Tok::punct);
            i = lead + 1;
        }
        while (i < n) {
            if (s[i] == '`') {
                const auto e = s.find('`', i + 1);
                const std::size_t end = e == std::string_view::npos ? n : e + 1;
                emit(i, end, Tok::string); i = end; continue;
            }
            if (s[i] == '[') {
                const auto c = s.find("](", i);
                const auto e = c == std::string_view::npos ? c : s.find(')', c);
                if (e != std::string_view::npos) {
                    emit(i, c + 1, Tok::function); emit(c + 1, e + 1, Tok::comment); i = e + 1; continue;
                }
            }
            if (starts(i, "**")) {
                const auto e = s.find("**", i + 2);
                if (e != std::string_view::npos) { emit(i, e + 2, Tok::keyword); i = e + 2; continue; }
            }
            std::size_t j = i;
            while (j < n && s[j] != '`' && s[j] != '[' && !(s[j] == '*' && j + 1 < n && s[j + 1] == '*')) ++j;
            if (j == i) ++j;
            emit(i, j, Tok::text);
            i = j;
        }
        return st;
    }

    // ── markup is tags and what is between them ─────────────────────────
    if (lang.markup) {
        const auto name_char = [&](std::size_t at) {
            return ident_char(static_cast<unsigned char>(s[at])) || s[at] == '-' || s[at] == ':' || s[at] == '.';
        };
        const auto same = [&](std::size_t at, std::string_view w) {   // <SCRIPT> is <script>
            if (at + w.size() > n) return false;
            for (std::size_t k = 0; k < w.size(); ++k) if ((s[at + k] | 0x20) != w[k]) return false;
            return at + w.size() == n || !name_char(at + w.size());
        };
        std::string_view attribute;   // the name whose value comes next
        while (i < n) {
            if (st.inner && !st.tag) {   // a script or a style sheet, to its closing tag wherever that is
                std::size_t e = s.find("</", i);
                while (e != std::string_view::npos && !same(e + 2, "script") && !same(e + 2, "style")) e = s.find("</", e + 2);
                lex_inner(i, e == std::string_view::npos ? n : e);
                if (e == std::string_view::npos) return st;
                st = LineState{};
                i = e;
                continue;
            }
            if (st.block_comment) {
                const auto e = s.find("-->", i);
                if (e == std::string_view::npos) { emit(i, n, Tok::comment); return st; }
                emit(i, e + 3, Tok::comment); i = e + 3; st.block_comment = 0;
                continue;
            }
            const char c = s[i];
            if (!st.tag) {
                if (starts(i, "<!--")) {
                    const auto e = s.find("-->", i + 4);
                    if (e == std::string_view::npos) { emit(i, n, Tok::comment); st.block_comment = 1; return st; }
                    emit(i, e + 3, Tok::comment); i = e + 3;
                    continue;
                }
                if (c == '<' && i + 1 < n && (ident_start(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '/' ||
                                              s[i + 1] == '!' || s[i + 1] == '?')) {
                    std::size_t j = i + 1;
                    const bool decl = s[j] == '!' || s[j] == '?';   // <!DOCTYPE html>, <?xml ?>
                    if (s[j] == '/' || decl) ++j;
                    emit(i, j, Tok::punct);
                    std::size_t k = j;
                    while (k < n && name_char(k)) ++k;
                    emit(j, k, decl ? Tok::macro : Tok::keyword);
                    const bool opens = j == i + 1 && lang.embedded && !nested;
                    st.tag = opens && same(j, "script") ? 2 : opens && same(j, "style") ? 3 : 1;
                    st.inner = 0;
                    i = k;
                    continue;
                }
                if (c == '&') {   // &amp; &#160;
                    std::size_t j = i + 1;
                    while (j < n && (ident_char(static_cast<unsigned char>(s[j])) || s[j] == '#')) ++j;
                    if (j < n && s[j] == ';' && j > i + 1) { emit(i, j + 1, Tok::constant); i = j + 1; continue; }
                }
                std::size_t j = i + 1;
                while (j < n && s[j] != '<' && s[j] != '&') ++j;
                emit(i, j, Tok::text); i = j;
                continue;
            }
            if (c == ' ' || c == '\t') { ++i; continue; }
            if (c == '>') {
                emit(i, i + 1, Tok::punct); ++i;
                if (st.tag >= 2 && !st.inner) st.inner = inner_number(lang.embedded.named(st.tag == 2 ? "javascript" : "css"));
                st.tag = 0;
                continue;
            }
            if ((c == '/' || c == '?') && i + 1 < n && s[i + 1] == '>') {
                emit(i, i + 2, Tok::punct); i += 2;
                st.tag = 0; st.inner = 0;
                continue;
            }
            if (c == '"' || c == '\'') {
                const auto e = s.find(c, i + 1);
                const std::size_t end = e == std::string_view::npos ? n : e + 1;
                emit(i, end, Tok::string);
                // <script lang="ts">, <style lang="scss">, <script type="application/json">
                if (st.tag >= 2 && e != std::string_view::npos) {
                    const std::string_view value = s.substr(i + 1, e - i - 1);
                    if (attribute == "lang") st.inner = inner_number(lang.embedded.named(value));
                    else if (attribute == "type" && value.ends_with("json")) st.inner = inner_number(lang.embedded.named("json"));
                }
                i = end;
                continue;
            }
            if (c == '=') { emit(i, i + 1, Tok::op); ++i; continue; }
            if (ident_start(static_cast<unsigned char>(c)) || c == '@' || c == ':' || c == '#') {   // Vue's @click, :value, #slot
                std::size_t j = i + 1;
                while (j < n && (name_char(j) || s[j] == '@')) ++j;
                emit(i, j, Tok::property);
                attribute = s.substr(i, j - i);
                i = j;
                continue;
            }
            emit(i, i + 1, Tok::text); ++i;
        }
        return st;
    }

    // Past the close of the block comment that is `depth` deep at `from`, or
    // npos when the line ends inside it (`depth`: how deep it ends).
    const auto block_end = [&](std::size_t from, std::uint8_t& depth, bool second = false) -> std::size_t {
        const std::string_view open = second ? lang.block_open2 : lang.block_open;
        const std::string_view close = second ? lang.block_close2 : lang.block_close;
        while (from <= n) {
            const auto e = s.find(close, from);
            if (second || lang.nested_comments) {
                const auto o = s.find(open, from);
                if (o != std::string_view::npos && (e == std::string_view::npos || o < e)) {
                    if (depth < 255) ++depth;
                    from = o + open.size();
                    continue;
                }
            }
            if (e == std::string_view::npos) break;
            from = e + close.size();
            if (--depth == 0) return from;
        }
        return std::string_view::npos;
    };
    // Past the " that closes a raw string with `hashes` #s after it, or npos.
    const auto raw_end = [&](std::size_t from, std::size_t hashes) -> std::size_t {
        for (auto q = s.find('"', from); q != std::string_view::npos; q = s.find('"', q + 1)) {
            std::size_t h = 0;
            while (h < hashes && q + 1 + h < n && s[q + 1 + h] == '#') ++h;
            if (h == hashes) return q + 1 + hashes;
        }
        return std::string_view::npos;
    };
    // Past the )x" that closes a C++ raw string whose delimiter hashes to `delimiter`, or npos.
    const auto paren_raw_end = [&](std::size_t from, std::uint32_t delimiter) -> std::size_t {
        for (auto q = s.find(')', from); q != std::string_view::npos; q = s.find(')', q + 1)) {
            std::size_t e = q + 1;
            while (e < n && e - q <= 17 && s[e] != '"' && s[e] != ')') ++e;
            if (e < n && s[e] == '"' && word_hash(s.substr(q + 1, e - q - 1)) == delimiter) return e + 1;
        }
        return std::string_view::npos;
    };
    // The literal that begins at `from` and is delimited from `open` on: %w[a b], ~r/x/i, q{..}.
    // True when the line ends inside it.
    const auto delimited = [&](std::size_t from, std::size_t open) {
        std::uint32_t depth = 1;
        const char close = literal_closer(s[open]);
        std::size_t e = delimited_end(s, open + 1, close, depth);
        if (e == std::string_view::npos) {
            emit(from, n, Tok::string);
            st.string = str_delimited; st.more = static_cast<std::uint8_t>(close); st.hash = depth;
            return true;
        }
        while (e < n && letter(s[e])) ++e;   // the modifiers: /x/i, ~w[a b]a
        emit(from, e, Tok::string);
        i = e;
        return false;
    };
    // Past the ]==] that closes a Lua string or comment of `level` =s, or npos.
    const auto long_end = [&](std::size_t from, std::size_t level) -> std::size_t {
        for (auto q = s.find(']', from); q != std::string_view::npos; q = s.find(']', q + 1)) {
            std::size_t e = q + 1;
            while (e < n && e - q - 1 < level && s[e] == '=') ++e;
            if (e - q - 1 == level && e < n && s[e] == ']') return e + 1;
        }
        return std::string_view::npos;
    };
    // s[from, to) as this language's code, standing in a string.
    const auto lex_code = [&](std::size_t from, std::size_t to) {
        const std::size_t first = out.size();
        (void)highlight_line(lang, s.substr(from, to - from), LineState{}, out, true);
        for (std::size_t k = first; k < out.size(); ++k) {
            out[k].start += static_cast<std::uint32_t>(from);
            out[k].end += static_cast<std::uint32_t>(from);
        }
    };
    // Where the bracket that `open` opened before `from` closes (the strings between are skipped), or npos.
    const auto bracket_end = [&](std::size_t from, char open) -> std::size_t {
        const char close = open == '(' ? ')' : '}';
        int depth = 1;
        for (std::size_t j = from; j < n; ++j) {
            const char ch = s[j];
            if (ch == '\\') { ++j; continue; }
            if (ch == '"' || ch == '\'' || ch == '`') {
                std::size_t e = j + 1;
                while (e < n && s[e] != ch) e += s[e] == '\\' ? 2 : 1;
                if (e >= n) return std::string_view::npos;
                j = e;
            }
            else if (ch == open) ++depth;
            else if (ch == close && --depth == 0) return j;
        }
        return std::string_view::npos;
    };
    const auto interpolates = [&](char quote) {
        return !lang.interpolation.empty() && lang.interpolating.find(quote) != std::string_view::npos;
    };
    // The string that began at `start`, read from `from` to its `close`: past that, or npos when the
    // line ends in it. `opener` (none: nothing) begins an expression in it, which is read as code:
    // "${x.y}", "#{x}", "\(x)", f"{x}"; and "$name" is a name.
    const auto string_body = [&](std::size_t start, std::size_t from, std::string_view close, bool escapes,
                                 std::string_view opener) -> std::size_t {
        const std::size_t bracket = opener.find_first_of("{(");
        std::size_t j = from;
        while (j < n) {
            if (bracket != std::string_view::npos && starts(j, opener)) {
                const std::size_t in = j + bracket + 1;
                if (opener.size() == 1 && in < n && s[in] == opener[0]) { j += 2; continue; }   // f"{{"
                const std::size_t e = bracket_end(in, opener[bracket]);
                if (e != std::string_view::npos) {
                    emit(start, j, Tok::string);
                    if (lang.dollar_vars && opener[0] == '$' && opener[bracket] == '{') emit(j, e + 1, Tok::special);   // ${HOME}
                    else {
                        emit(j, in, Tok::special);
                        lex_code(in, e);
                        emit(e, e + 1, Tok::special);
                    }
                    start = j = e + 1;
                    continue;
                }
            }
            if (s[j] == '\\' && escapes) { j += 2; continue; }
            if (starts(j, close)) {
                // Nix: ''$ is a $, ''' is a '' and ''\n an escape; where nothing is escaped, "" is a "
                if (close == "''" && j + 2 < n && (s[j + 2] == '$' || s[j + 2] == '\'' || s[j + 2] == '\\')) { j += 3; continue; }
                if (!escapes && close.size() == 1 && close[0] == '"' && j + 1 < n && s[j + 1] == '"') { j += 2; continue; }
                emit(start, j + close.size(), Tok::string);
                return j + close.size();
            }
            if (lang.heredocs == 1 && bracket != std::string_view::npos && s[j] == '$' && j + 1 < n && s[j + 1] == '(') {   // a shell's "$(date)"
                const std::size_t e = bracket_end(j + 2, '(');
                if (e != std::string_view::npos) {
                    emit(start, j, Tok::string);
                    emit(j, j + 2, Tok::special);
                    lex_code(j + 2, e);
                    emit(e, e + 1, Tok::special);
                    start = j = e + 1;
                    continue;
                }
            }
            if (lang.dollar_names && bracket != std::string_view::npos && opener.size() > 1 && s[j] == '$' && j + 1 < n &&
                ident_start(static_cast<unsigned char>(s[j + 1]))) {
                std::size_t e = j + 2;
                while (e < n && ident_char(static_cast<unsigned char>(s[e]))) ++e;
                emit(start, j, Tok::string);
                emit(j, e, Tok::special);
                start = j = e;
                continue;
            }
            ++j;
        }
        emit(start, n, Tok::string);
        return std::string_view::npos;
    };
    // What begins an expression in a string that says it holds them: f"{x}", $"{x}"; Scala's s"${x}".
    const std::string_view format_opener = lang.interpolation.empty() ? std::string_view{"{"} : lang.interpolation;
    // Templates and JSX nest: what the line is inside of is a stack (detail::Mode), which LineState::hash carries.
    const bool stacked = lang.jsx || (lang.backtick_strings && interpolates('`'));
    // The `template` that began at `start`, read from `from`: to its closing ` or to a ${, which begins code.
    // False when the line ends in it.
    const auto template_from = [&](std::size_t start, std::size_t from) {
        for (std::size_t j = from; j < n; ++j) {
            if (s[j] == '\\') { ++j; continue; }
            if (s[j] == '`') { emit(start, j + 1, Tok::string); mode_pop(st.hash); i = j + 1; return true; }
            if (starts(j, lang.interpolation)) {
                emit(start, j, Tok::string);
                emit(j, j + lang.interpolation.size(), Tok::special);
                mode_push(st.hash, mode_brace);
                i = j + lang.interpolation.size();
                return true;
            }
        }
        emit(start, n, Tok::string);
        i = n;
        return false;
    };
    // <name of a JSX element, opening: its attributes follow, to the >.
    const auto element_tag = [&](std::size_t name_end) {
        emit(i, i + 1, Tok::punct);
        emit(i + 1, name_end, s[i + 1] >= 'a' && s[i + 1] <= 'z' ? Tok::keyword : Tok::type);
        mode_push(st.hash, mode_tag);
        i = name_end;
    };
    const auto tag_name_end = [&](std::size_t from) {
        while (from < n && (ident_char(static_cast<unsigned char>(s[from])) || s[from] == '.' || s[from] == '-' || s[from] == ':')) ++from;
        return from;
    };

    // ── continuing constructs from the previous line ────────────────────
    // a heredoc, to the line that is its terminator (bit 0: indented; bit 1: more may follow it; bit 2: as written)
    if (st.string == str_heredoc) {
        std::size_t a = 0;
        if (st.more & 1) while (a < n && (s[a] == ' ' || s[a] == '\t')) ++a;
        std::size_t b = a;
        while (b < n && ident_char(static_cast<unsigned char>(s[b]))) ++b;
        const bool ends = b > a && (b == n || (st.more & 2)) && word_hash(s.substr(a, b - a)) == st.hash;
        if (!ends) {
            if (st.more & 4) emit(0, n, Tok::string);
            else (void)string_body(0, 0, {}, true, lang.interpolation);
            return st;
        }
        emit(0, b, Tok::string);
        st.string = 0; st.more = 0;
        st.hash = 0;
        i = b;
    }
    if (lang.pod) {
        const bool directive = n > 1 && s[0] == '=' && ((s[1] >= 'a' && s[1] <= 'z') || (s[1] >= 'A' && s[1] <= 'Z'));
        if (st.block_comment || directive) {
            emit(0, n, Tok::comment);
            st.block_comment = directive && s.starts_with("=cut") ? 0 : 1;
            return st;
        }
    }
    if (st.block_comment) {
        const auto e = block_end(0, st.block_comment, st.more != 0);
        if (e == std::string_view::npos) { emit(0, n, Tok::comment); return st; }
        emit(0, e, Tok::comment);
        i = e;
        st.more = 0;
    }
    if (st.string == str_raw) {
        const auto e = raw_end(0, st.more);
        if (e == std::string_view::npos) { emit(0, n, Tok::string); return st; }
        emit(0, e, Tok::string);
        i = e;
        st.string = 0; st.more = 0;
    } else if (st.string == str_paren_raw) {
        const auto e = paren_raw_end(0, st.hash);
        if (e == std::string_view::npos) { emit(0, n, Tok::string); return st; }
        emit(0, e, Tok::string);
        i = e;
        st.string = 0;
        st.hash = 0;
    } else if (st.string == str_delimited) {
        std::uint32_t depth = st.hash;
        std::size_t e = delimited_end(s, 0, static_cast<char>(st.more), depth);
        st.hash = depth;
        if (e == std::string_view::npos) { emit(0, n, Tok::string); return st; }
        while (e < n && letter(s[e])) ++e;
        emit(0, e, Tok::string);
        i = e;
        st.string = 0; st.more = 0;
        st.hash = 0;
    } else if (st.string == str_long && lang.long_brackets) {   // (hash: it is a comment)
        const Tok kind = st.hash ? Tok::comment : Tok::string;
        const auto e = long_end(0, st.more);
        if (e == std::string_view::npos) { emit(0, n, kind); return st; }
        emit(0, e, kind);
        i = e;
        st.string = 0; st.more = 0;
        st.hash = 0;
    } else if (st.string) {
        const std::string_view close = st.string == 1 ? "\"\"\"" : st.string == 2 ? "'''" : st.string == 3 ? "`" : lang.string_close;
        const bool as_written = st.string != 4 && st.more == 2;   // (a raw """ string)
        const std::string_view opener = as_written ? std::string_view{} : st.string != 4 && st.more ? format_opener
                                        : interpolates(st.string == 4 ? lang.string_open[0] : close[0]) ? lang.interpolation
                                                                                                        : std::string_view{};
        const auto e = string_body(0, 0, close, st.string != 4 && !as_written, opener);
        if (e == std::string_view::npos) return st;
        i = e;
        st.string = 0; st.more = 0;
    }

    // Typst: = Title
    if (lang.equals_headings && i == 0) {
        std::size_t lead = 0;
        while (lead < n && s[lead] == ' ') ++lead;
        std::size_t j = lead;
        while (j < n && s[j] == '=') ++j;
        if (j > lead && j < n && s[j] == ' ') { emit(lead, n, Tok::heading); return st; }
    }

    // Leading `#` lines: C preprocessor.
    if (lang.hash_preproc) {
        std::size_t lead = 0;
        while (lead < n && (s[lead] == ' ' || s[lead] == '\t')) ++lead;
        if (lead < n && s[lead] == '#' && i == 0 && !(lang.hash_strings && lead + 1 < n && (s[lead + 1] == '"' || s[lead + 1] == '#'))) {
            std::size_t j = lead + 1;
            while (j < n && s[j] == ' ') ++j;
            while (j < n && ident_char(static_cast<unsigned char>(s[j]))) ++j;
            emit(lead, j, Tok::macro);
            i = j;
            while (i < n && s[i] == ' ') ++i;
            if (i < n && s[i] == '<') {
                const auto e = s.find('>', i);
                if (e != std::string_view::npos) { emit(i, e + 1, Tok::string); i = e + 1; }
            }
        }
    }

    // TOML/INI [section], key = value; YAML key: value, - key: value
    if (lang.ini_like) {
        std::size_t lead = 0;
        while (lead < n && s[lead] == ' ') ++lead;
        if (lead + 1 < n && s[lead] == '-' && s[lead + 1] == ' ') { lead += 2; while (lead < n && s[lead] == ' ') ++lead; i = lead; }
        if (lead < n && s[lead] == '[') {
            auto e = s.find(']', lead);
            if (e != std::string_view::npos && s[lead + 1] == '[' && e + 1 < n && s[e + 1] == ']') ++e;   // TOML's [[table]]
            if (e != std::string_view::npos) { emit(lead, e + 1, Tok::type); i = e + 1; }
        } else if (lead < n && ident_start(static_cast<unsigned char>(s[lead]))) {
            std::size_t j = lead;
            while (j < n && (ident_char(static_cast<unsigned char>(s[j])) || s[j] == '-' || s[j] == '.')) ++j;
            std::size_t k = j;
            while (k < n && (s[k] == ' ' || s[k] == '\t')) ++k;
            const bool colon = k < n && s[k] == ':' && (k + 1 == n || s[k + 1] == ' ' || s[k + 1] == '\t');   // not a URL's "http://"
            if ((k < n && s[k] == '=') || colon) { emit(lead, j, Tok::property); i = j; }
        }
    }

    // CSS: `a:hover {` is a selector, `color: red` a declaration; in `a:hover { color: red }` both
    std::size_t selector_end = 0;
    if (lang.key_colon) {
        const auto tail = s.find_last_not_of(" \t");
        // (a line that ends in a comma is a selector's, unless it reads `name: value,`)
        if (tail != std::string_view::npos &&
            (s[tail] == '{' || (s[tail] == ',' && !(lang.selectors && s.find(": ") != std::string_view::npos))))
            selector_end = n;
        else if (const auto brace = s.find('{'); brace != std::string_view::npos) selector_end = brace;
    }
    // Whether `at` is in a rule's selector. Where rules nest on one line
    // (`@media (..) { a:hover { color: red } }`) each name is asked: what it
    // runs up to is a { for a selector, a ; or } for a declaration.
    std::size_t asked_from = 1, asked_to = 0;
    bool asked = false;
    const auto in_selector = [&](std::size_t at) {
        if (!lang.selectors) return at < selector_end;
        if (at >= asked_from && at <= asked_to) return asked;
        asked_from = at;
        asked = selector_end == n;   // (the line ends in the selector, or in a value of many lines)
        std::size_t q = at;
        for (; q < n; ++q) {
            if (s[q] == '{' && q > 0 && s[q - 1] == '#') {   // SCSS's #{$name}
                q = s.find('}', q);
                if (q == std::string_view::npos) { q = n; break; }
                continue;
            }
            if (s[q] == '{' || s[q] == ';' || s[q] == '}') { asked = s[q] == '{'; break; }
        }
        asked_to = q;
        return asked;
    };
    int introduced = 0;   // def_names: what the next name is (detail::introduces)
    const auto word_char = [&](std::size_t at) {
        const char ch = s[at];
        if (ident_char(static_cast<unsigned char>(ch))) return true;
        if (lang.word_chars.find(ch) == std::string_view::npos) return false;
        // `x != y`, `a ?= b`: the operator's, not the name's
        return !((ch == '!' || ch == '?' || ch == '<' || ch == '>') && at + 1 < n && s[at + 1] == '=');
    };
    // Whether a value ends just before here: then / divides and % is a remainder,
    // where after `=`, `(`, `return` or nothing at all they begin a literal.
    const std::size_t first_span = out.size();
    const auto after_value = [&] {
        if (out.size() == first_span) return false;
        const Span& p = out.back();
        const std::string_view w = s.substr(p.start, p.end - p.start);
        switch (p.kind) {
        case Tok::op: return w.back() == '>' && w != "=>";   // (`<p> /usr/bin </p>`: nothing is compared with a regex)
        case Tok::comment: return false;
        case Tok::punct: return w == ")" || w == "]" || w == "}";
        case Tok::keyword: return w == "this" || w == "super" || w == "self";
        // (`split /,/`, `puts %w[a b]`: a command's name takes what follows; $x and self are values)
        case Tok::special: return !lang.dollar_vars || !ident_start(static_cast<unsigned char>(w[0])) || w == "self";
        default: return true;
        }
    };

    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const std::uint32_t mode = stacked ? mode_of(st.hash) : std::uint32_t{mode_code};
        if (mode == mode_template) {
            if (!template_from(i, i)) return st;
            continue;
        }
        if (mode >= mode_element && mode <= mode_element_last) {   // an element's children: text, to a < or a {
            std::size_t j = i;
            while (j < n && s[j] != '<' && s[j] != '{' && s[j] != '&') ++j;
            if (j > i) { emit(i, j, Tok::text); i = j; continue; }
            if (c == '&') {   // &amp; &#160;
                std::size_t e = i + 1;
                while (e < n && (ident_char(static_cast<unsigned char>(s[e])) || s[e] == '#')) ++e;
                const bool entity = e < n && s[e] == ';' && e > i + 1;
                emit(i, entity ? e + 1 : i + 1, entity ? Tok::constant : Tok::text);
                i = entity ? e + 1 : i + 1;
                continue;
            }
            if (c == '{') { emit(i, i + 1, Tok::punct); mode_push(st.hash, mode_brace); ++i; continue; }
            if (i + 1 < n && s[i + 1] == '/') {   // </name>
                std::size_t k = tag_name_end(i + 2);
                emit(i, i + 2, Tok::punct);
                emit(i + 2, k, s[i + 2] >= 'a' && s[i + 2] <= 'z' ? Tok::keyword : Tok::type);
                while (k < n && s[k] == ' ') ++k;
                if (k < n && s[k] == '>') { emit(k, k + 1, Tok::punct); ++k; }
                element_close(st.hash);
                i = k;
                continue;
            }
            if (i + 1 < n && (ident_start(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '>')) {
                element_tag(tag_name_end(i + 1));
                continue;
            }
            emit(i, i + 1, Tok::text); ++i;
            continue;
        }
        if (c == ' ' || c == '\t') { ++i; continue; }
        if (mode == mode_tag) {   // attributes, to the > (its children follow) or the />
            if (c == '>') { emit(i, i + 1, Tok::punct); ++i; mode_pop(st.hash); element_open(st.hash); continue; }
            if (c == '/' && i + 1 < n && s[i + 1] == '>') { emit(i, i + 2, Tok::punct); i += 2; mode_pop(st.hash); continue; }
            if (c == '{') { emit(i, i + 1, Tok::punct); mode_push(st.hash, mode_brace); ++i; continue; }
            if (c == '"' || c == '\'') {
                const auto e = s.find(static_cast<char>(c), i + 1);
                const std::size_t end = e == std::string_view::npos ? n : e + 1;
                emit(i, end, Tok::string); i = end;
                continue;
            }
            if (c == '=') { emit(i, i + 1, Tok::op); ++i; continue; }
            if (ident_start(c)) {
                std::size_t j = i + 1;
                while (j < n && (ident_char(static_cast<unsigned char>(s[j])) || s[j] == '-' || s[j] == ':')) ++j;
                emit(i, j, Tok::property); i = j;
                continue;
            }
            emit(i, i + 1, Tok::text); ++i;
            continue;
        }

        // attributes (before comments: PHP's #[Attribute] where # is one)
        if (lang.hash_attributes && c == '#' && i + 1 < n && (s[i + 1] == '[' || s[i + 1] == '!')) {
            int depth = 0;
            std::size_t j = i + 1;
            for (; j < n; ++j) {
                if (s[j] == '[') ++depth;
                else if (s[j] == ']' && --depth == 0) { ++j; break; }
            }
            emit(i, j, Tok::macro); i = j; continue;
        }

        // comments (the block first: Lua's --[[ begins with its line comment), and Lua's [==[ strings ]==]
        if (lang.long_brackets && (c == '[' || starts(i, "--["))) {
            const std::size_t b = i + (c == '[' ? 0 : 2);
            std::size_t e = b + 1;
            while (e < n && s[e] == '=') ++e;
            const std::size_t level = e - b - 1;
            if (e < n && s[e] == '[' && level < 255) {
                const Tok kind = c == '[' ? Tok::string : Tok::comment;
                const auto end = long_end(e + 1, level);
                if (end == std::string_view::npos) {
                    emit(i, n, kind);
                    st.string = str_long; st.more = static_cast<std::uint8_t>(level); st.hash = kind == Tok::comment;
                    return st;
                }
                emit(i, end, kind); i = end;
                continue;
            }
        }
        if (starts(i, lang.block_open)) {
            std::uint8_t depth = 1;
            const auto e = block_end(i + lang.block_open.size(), depth);
            if (e == std::string_view::npos) { emit(i, n, Tok::comment); st.block_comment = depth; return st; }
            emit(i, e, Tok::comment);
            i = e;
            continue;
        }
        if (starts(i, lang.block_open2)) {
            std::uint8_t depth = 1;
            const auto e = block_end(i + lang.block_open2.size(), depth, true);
            if (e == std::string_view::npos) { emit(i, n, Tok::comment); st.block_comment = depth; st.more = 1; return st; }
            emit(i, e, Tok::comment);
            i = e;
            continue;
        }
        if ((starts(i, lang.line_comment) && (!lang.comment_leads || s.find_first_not_of(" \t") == i)) || starts(i, lang.line_comment2)) {
            // a lone # begins a comment where a word could begin: not in a#b, http://x/#top, color=#fff
            const bool lone_hash = c == '#' && (starts(i, lang.line_comment) ? lang.line_comment.size() : lang.line_comment2.size()) == 1;
            const char before = i > 0 ? s[i - 1] : ' ';
            if (!lone_hash || before == ' ' || before == '\t' || std::string_view{";,(){}[]"}.find(before) != std::string_view::npos) {
                emit(i, n, Tok::comment);
                return st;
            }
        }

        // a rule's selector: .class, #id, :hover and ::after
        if (lang.selectors && (c == '.' || c == '#' || c == ':') && in_selector(i)) {
            const std::size_t at = i + (c == ':' && i + 1 < n && s[i + 1] == ':' ? 2 : 1);
            if (at < n && (ident_start(static_cast<unsigned char>(s[at])) || (s[at] == '-' && c != ':'))) {
                std::size_t j = at + 1;
                while (j < n && word_char(j)) ++j;
                emit(i, j, c == '.' ? Tok::type : c == '#' ? Tok::constant : Tok::keyword); i = j;
                continue;
            }
        }

        // decorators
        if (lang.at_decorators && c == '@' && i + 1 < n && ident_start(static_cast<unsigned char>(s[i + 1]))) {
            std::size_t j = i + 1;
            while (j < n && (ident_char(static_cast<unsigned char>(s[j])) || s[j] == '.')) ++j;
            emit(i, j, Tok::macro); i = j; continue;
        }
        if (lang.hash_names && c == '#' && i + 1 < n && ident_start(static_cast<unsigned char>(s[i + 1]))) {
            std::size_t j = i + 1;
            while (j < n && (ident_char(static_cast<unsigned char>(s[j])) || s[j] == '-')) ++j;
            emit(i, j, Tok::macro); i = j; continue;
        }
        if (lang.dollar_vars && c == '$') {
            std::size_t j = i + 1;
            if (j < n && s[j] == '{') { const auto e = s.find('}', j); j = e == std::string_view::npos ? n : e + 1; }
            else if (lang.paren_vars && j < n && s[j] == '(') {   // $(NAME); $(shell ls) is a call, and the $ its sign
                std::size_t e = j + 1;
                while (e < n && (ident_char(static_cast<unsigned char>(s[e])) || s[e] == '.' || s[e] == '-')) ++e;
                if (e < n && s[e] == ')' && e > j + 1) j = e + 1;
            }
            else if (lang.paren_vars && j < n && std::string_view{"@<^+|%?*"}.find(s[j]) != std::string_view::npos) ++j;
            else if (j < n && std::string_view{"#*!$-"}.find(s[j]) != std::string_view::npos) ++j;   // $# $* $! $$ $-
            else while (j < n && (ident_char(static_cast<unsigned char>(s[j])) || s[j] == '?' || s[j] == '@')) ++j;
            emit(i, j, Tok::special); i = j; continue;
        }

        // lifetimes: 'a (but 'a' is a char)
        if (lang.lifetimes && c == '\'' && i + 2 < n && ident_start(static_cast<unsigned char>(s[i + 1])) &&
            s[i + 2] != '\'') {
            std::size_t j = i + 1;
            while (j < n && ident_char(static_cast<unsigned char>(s[j]))) ++j;
            emit(i, j, Tok::special); i = j; continue;
        }

        // 'a' and '\n' are characters; any other ' is a name's or an operator
        if (lang.char_ticks && c == '\'') {
            std::size_t j = i + 1;
            if (j < n && s[j] == '\\') {
                j += 2;
                while (j < n && j < i + 10 && s[j] != '\'') ++j;
            } else if (j < n) {
                ++j;
                while (j < n && (static_cast<unsigned char>(s[j]) & 0xC0) == 0x80) ++j;   // one character, of however many bytes
            }
            if (j < n && s[j] == '\'' && j > i + 1) { emit(i, j + 1, Tok::string); i = j + 1; continue; }
            emit(i, i + 1, Tok::text);
            ++i;
            continue;
        }

        // templates and JSX: what a ` begins, what a } ends, and the < of an element
        if (stacked) {
            if (c == '`' && lang.backtick_strings) {
                mode_push(st.hash, mode_template);
                if (!template_from(i, i + 1)) return st;
                continue;
            }
            if (c == '{' && mode != mode_code) { brace_open(st.hash); emit(i, i + 1, Tok::punct); ++i; introduced = 0; continue; }
            if (c == '}' && mode != mode_code) {
                brace_close(st.hash);
                emit(i, i + 1, mode_of(st.hash) == mode_template ? Tok::special : Tok::punct); ++i;
                continue;
            }
            if (lang.jsx && c == '<' && i + 1 < n && (ident_start(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '>') &&
                !after_value()) {
                // not the <T,>(x: T) => x, <T extends U>, <T = U> and <T>(x: T) => T of a generic function
                const std::size_t k = tag_name_end(i + 1);
                std::size_t a = k;
                while (a < n && s[a] == ' ') ++a;
                const bool generic = a < n && (s[a] == ',' || s[a] == '=' || (starts(a, "extends") && a > k) ||
                                               (s[a] == '>' && k > i + 1 && a + 1 < n && s[a + 1] == '(' &&
                                                s.find("</", a) == std::string_view::npos));
                if (!generic) { element_tag(k); continue; }
            }
        }

        // strings: "..", '..', """..""", and what one may begin with (Python's r"..", f"{x}"; C#'s $"{x}")
        std::size_t quote_at = i;   // (past what the string begins with)
        bool format = false;        // f"{x}": a { begins an expression
        bool verbatim = false;      // @"..": a \ is itself
        bool raw = false;           // r'..' where a plain string holds expressions: this one holds none
        if (lang.string_prefixes.find(static_cast<char>(c)) != std::string_view::npos &&
            !(i > 0 && ident_char(static_cast<unsigned char>(s[i - 1])))) {
            while (quote_at < n && quote_at - i < 3 && lang.string_prefixes.find(s[quote_at]) != std::string_view::npos) {
                format = format || s[quote_at] == 'f' || s[quote_at] == 'F' || s[quote_at] == '$';
                verbatim = verbatim || s[quote_at] == '@';
                ++quote_at;
            }
            if (quote_at >= n || (s[quote_at] != '"' && s[quote_at] != '\'') || lang.quotes.find(s[quote_at]) == std::string_view::npos) {
                quote_at = i; format = verbatim = false;
            }
            // (what a prefix says where the language's strings hold expressions: the other thing.
            // Scala's s"$x" and Lean's s!"{x}" hold them, a plain ".." none; Dart's r'$x' holds none)
            else if (!lang.interpolation.empty()) {
                raw = interpolates(s[quote_at]);
                format = !raw;
                verbatim = verbatim || raw;
            }
        }
        // #"as written"#
        if (lang.hash_strings && c == '#') {
            std::size_t hashes = 0;
            while (i + hashes < n && s[i + hashes] == '#') ++hashes;
            if (i + hashes < n && s[i + hashes] == '"' && hashes < 255) {
                const auto e = raw_end(i + hashes + 1, hashes);
                if (e == std::string_view::npos) {
                    emit(i, n, Tok::string);
                    st.string = str_raw; st.more = static_cast<std::uint8_t>(hashes);
                    return st;
                }
                emit(i, e, Tok::string); i = e;
                continue;
            }
        }
        if (starts(i, lang.line_string)) { emit(i, n, Tok::string); return st; }
        if (starts(i, lang.string_open)) {
            const auto e = string_body(i, i + lang.string_open.size(), lang.string_close, false,
                                       interpolates(lang.string_open[0]) ? lang.interpolation : std::string_view{});
            if (e == std::string_view::npos) { st.string = str_long; return st; }
            i = e;
            continue;
        }
        if (lang.triple_quotes && (starts(quote_at, "\"\"\"") || starts(quote_at, "'''"))) {
            const std::string_view quote = s.substr(quote_at, 3);
            const std::string_view opener = raw ? std::string_view{} : format ? format_opener
                                            : interpolates(quote[0]) ? lang.interpolation : std::string_view{};
            const auto e = string_body(i, quote_at + 3, quote, !raw, opener);
            if (e == std::string_view::npos) {
                st.string = quote[0] == '"' ? str_triple_double : str_triple_single;
                st.more = raw ? 2 : format ? 1 : 0;
                return st;
            }
            i = e;
            continue;
        }
        if (lang.quotes.find(s[quote_at]) != std::string_view::npos) {
            const char quote = s[quote_at];
            if (!raw && (format || interpolates(quote))) {
                const auto e = string_body(i, quote_at + 1, s.substr(quote_at, 1), !verbatim,
                                           format ? format_opener : lang.interpolation);
                if (e == std::string_view::npos) {
                    if (quote == '`' && lang.backtick_strings) st.string = str_backtick;
                    return st;
                }
                i = e;
                continue;
            }
            std::size_t j = quote_at + 1;
            bool closed = false;
            while (j < n) {
                if (s[j] == '\\' && !verbatim) { j += 2; continue; }
                if (s[j] == quote) {
                    if (verbatim && quote == '"' && j + 1 < n && s[j + 1] == quote) { j += 2; continue; }   // @"a ""b"" c"
                    ++j; closed = true; break;
                }
                ++j;
            }
            j = std::min(j, n);
            if (!closed && quote == '`' && lang.backtick_strings) { emit(i, n, Tok::string); st.string = str_backtick; return st; }
            emit(i, j, (lang.string_keys && next_non_space(j) == ':') ? Tok::property : Tok::string);
            i = j;
            continue;
        }

        // :atom (not a ? b : c, nor A::B, nor key: value)
        if (lang.colon_atoms && c == ':' && i + 1 < n && ident_start(static_cast<unsigned char>(s[i + 1])) &&
            (i == 0 || !(ident_char(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == ':' || s[i - 1] == ')' || s[i - 1] == ']'))) {
            std::size_t j = i + 1;
            while (j < n && word_char(j)) ++j;
            emit(i, j, Tok::constant); i = j;
            introduced = 0;
            continue;
        }

        // numbers (and CSS's #1e1e2e, where a colour is written: not the selector's #id)
        if (lang.key_colon && c == '#' && lang.line_comment != "#" && !in_selector(i)) {
            std::size_t j = i + 1;
            while (j < n && ((s[j] >= '0' && s[j] <= '9') || ((s[j] | 0x20) >= 'a' && (s[j] | 0x20) <= 'f'))) ++j;
            if (j - i >= 4 && j - i <= 9 && (j == n || !ident_char(static_cast<unsigned char>(s[j])))) {
                emit(i, j, Tok::number); i = j;
                continue;
            }
        }
        if (digit(c) || (c == '.' && i + 1 < n && digit(static_cast<unsigned char>(s[i + 1])))) {
            std::size_t j = i + 1;
            const bool hex = c == '0' && j < n && (s[j] | 0x20) == 'x';
            // 1.5, 1.e5, 1.f and a version's 1.2.3; not the range of 0..n nor the call of 5.times and 1.max(2)
            const auto fraction = [&](std::size_t dot) {
                if (dot + 1 >= n) return true;
                const auto next = static_cast<unsigned char>(s[dot + 1]);
                if (digit(next)) return true;
                if (next == '.') return false;
                if (!ident_start(next)) return true;
                const bool suffix = std::string_view{"eEfFdDlL"}.find(static_cast<char>(next)) != std::string_view::npos;
                return suffix && (dot + 2 >= n || !letter(s[dot + 2]));
            };
            while (j < n && (ident_char(static_cast<unsigned char>(s[j])) || (s[j] == '.' && !hex && fraction(j)) ||
                             (s[j] == '\'' && j + 1 < n && ident_char(static_cast<unsigned char>(s[j + 1])) && !lang.char_ticks) ||
                             ((s[j] == '+' || s[j] == '-') && !hex && (s[j - 1] == 'e' || s[j - 1] == 'E'))))
                ++j;
            emit(i, j, Tok::number); i = j; introduced = 0; continue;
        }

        // r"..." and r#"..."#
        if (lang.raw_strings && (c == 'r' || (c == 'b' && i + 1 < n && s[i + 1] == 'r'))) {
            std::size_t q = i + (c == 'b' ? 2 : 1), hashes = 0;
            while (q + hashes < n && s[q + hashes] == '#') ++hashes;
            if (q + hashes < n && s[q + hashes] == '"' && hashes < 255) {
                const auto e = raw_end(q + hashes + 1, hashes);
                if (e == std::string_view::npos) {
                    emit(i, n, Tok::string);
                    st.string = 5; st.more = static_cast<std::uint8_t>(hashes);
                    return st;
                }
                emit(i, e, Tok::string); i = e;
                continue;
            }
        }
        // R"x(...)x", with the prefixes a string takes
        if (lang.paren_raw_strings && (c == 'R' || c == 'u' || c == 'U' || c == 'L')) {
            const std::size_t q = i + (starts(i, "u8") ? 2 : c == 'R' ? 0 : 1);
            if (q + 1 < n && s[q] == 'R' && s[q + 1] == '"') {
                std::size_t d = q + 2;
                while (d < n && d - q <= 18 && std::string_view{"() \\\""}.find(s[d]) == std::string_view::npos) ++d;
                if (d < n && s[d] == '(') {
                    const std::uint32_t delimiter = word_hash(s.substr(q + 2, d - q - 2));
                    const auto e = paren_raw_end(d + 1, delimiter);
                    if (e == std::string_view::npos) {
                        emit(i, n, Tok::string);
                        st.string = str_paren_raw; st.hash = delimiter;
                        return st;
                    }
                    emit(i, e, Tok::string); i = e;
                    continue;
                }
            }
        }

        // <<EOF: what follows this line, to the line that is EOF, is a string (of `<<~A, <<~B` to the line that is B)
        if (lang.heredocs && c == '<' && (st.string == str_none || st.string == str_heredoc) &&
            starts(i, lang.heredocs == 2 ? "<<<" : "<<")) {
            std::size_t j = i + (lang.heredocs == 2 ? 3 : 2);
            const bool indented = j < n && (s[j] == '-' || s[j] == '~');
            if (indented) ++j;
            const std::size_t op_end = j;
            if (lang.heredocs != 3) while (j < n && s[j] == ' ') ++j;   // cat << EOF (in Ruby `a << B` appends)
            const bool escaped = lang.heredocs == 1 && j < n && s[j] == '\\';   // <<\EOF
            if (escaped) ++j;
            const char quote = j < n && (s[j] == '"' || s[j] == '\'') ? s[j] : '\0';
            if (quote) ++j;
            std::size_t e = j;
            while (e < n && ident_char(static_cast<unsigned char>(s[e]))) ++e;
            // (`1 << n` shifts: an unquoted Ruby or Perl terminator is written in capitals, or after <<~;
            // in a shell's (( )) it is arithmetic)
            const bool named = e > j && !digit(static_cast<unsigned char>(s[j])) && (!quote || (e < n && s[e] == quote)) &&
                               (lang.heredocs != 3 || quote || indented || !(s[j] >= 'a' && s[j] <= 'z')) &&
                               (lang.heredocs != 1 || s.substr(0, i).find("((") == std::string_view::npos);
            if (named) {
                emit(i, op_end, Tok::op);
                emit(quote ? j - 1 : j, quote ? e + 1 : e, Tok::string);
                st.string = str_heredoc;
                // (as written, with nothing in it read: <<'EOF', and a shell's <<"EOF" and <<\EOF)
                const bool as_is = quote == '\'' || escaped || (quote && lang.heredocs == 1);
                st.more = static_cast<std::uint8_t>((indented || lang.heredocs == 2 ? 1 : 0) | (lang.heredocs == 2 ? 2 : 0) |
                                                    (as_is ? 4 : 0));
                st.hash = word_hash(s.substr(j, e - j));
                i = quote ? e + 1 : e;
                continue;
            }
        }

        // /re/flags, where no value stands before it (and not the / of a JSX </tag> or of the text after <tag>)
        if (lang.slash_regex && c == '/' && !(i > 0 && (s[i - 1] == '<' || s[i - 1] == '>')) && !after_value()) {
            std::size_t e = regex_end(s, i + 1);
            if (e != std::string_view::npos) {
                while (e < n && letter(s[e])) ++e;
                emit(i, e, Tok::string); i = e;
                continue;
            }
        }
        // %w[a b], %i[a b], %q(..), %r{..}, %(..): Ruby reads `x %w[a]` as the literal too, `x % w` and `x %(y)` not
        if (lang.percent_literals && c == '%' && i + 1 < n) {
            const bool lettered = i + 2 < n && std::string_view{"wWiIqQrsx"}.find(s[i + 1]) != std::string_view::npos;
            const std::size_t open = i + (lettered ? 2 : 1);
            const bool fits = std::string_view{lettered ? "([{<|!/" : "([{<|"}.find(s[open]) != std::string_view::npos;
            if (fits && (!after_value() || (lettered && s[i - 1] == ' '))) {
                if (delimited(i, open)) return st;
                continue;
            }
        }
        // ~r/x/i, ~w[a b], ~s(..), ~S""" of many lines
        if (lang.sigils && c == '~' && i + 2 < n && letter(s[i + 1])) {
            std::size_t open = i + 1;
            while (open < n && letter(s[open])) ++open;
            if (lang.triple_quotes && (starts(open, "\"\"\"") || starts(open, "'''"))) {
                const auto e = s.find(s.substr(open, 3), open + 3);
                if (e == std::string_view::npos) {
                    emit(i, n, Tok::string);
                    st.string = s[open] == '"' ? str_triple_double : str_triple_single;
                    return st;
                }
                emit(i, e + 3, Tok::string); i = e + 3;
                continue;
            }
            if (open < n && std::string_view{"/|\"'([{<"}.find(s[open]) != std::string_view::npos) {
                if (delimited(i, open)) return st;
                continue;
            }
        }

        // identifiers
        if (ident_start(c)) {
            std::size_t j = i + 1;
            while (j < n && word_char(j)) ++j;
            const std::string_view w = s.substr(i, j - i);
            // q{..}, qq(..), qw(a b), qr/x/, m/x/; s/a/b/g, tr/a/b/ and y/a/b/ have two parts. Not $h{s}, nor s => 1.
            if (lang.quote_words && j < n && std::string_view{"/{([<|!'\"#~^@%"}.find(s[j]) != std::string_view::npos &&
                !(i > 0 && std::string_view{"$@%&>{"}.find(s[i - 1]) != std::string_view::npos)) {
                const bool two = w == "s" || w == "tr" || w == "y";
                if (!two && (w == "q" || w == "qq" || w == "qw" || w == "qr" || w == "m")) {
                    if (delimited(i, j)) return st;
                    continue;
                }
                if (two) {
                    std::uint32_t depth = 1;
                    const char close = literal_closer(s[j]);
                    std::size_t e = delimited_end(s, j + 1, close, depth);
                    if (e != std::string_view::npos && close != s[j]) {   // s{a}{b}: the second part opens anew
                        while (e < n && s[e] == ' ') ++e;
                        const char close2 = e < n ? literal_closer(s[e]) : '\0';
                        depth = 1;
                        e = e < n && close2 != s[e] ? delimited_end(s, e + 1, close2, depth) : std::string_view::npos;
                    } else if (e != std::string_view::npos) {
                        depth = 1;
                        e = delimited_end(s, e, close, depth);
                    }
                    if (e != std::string_view::npos) {
                        while (e < n && letter(s[e])) ++e;
                        emit(i, e, Tok::string); i = e;
                        continue;
                    }
                }
            }
            std::array<char, 24> low{};
            std::string_view key = w;   // as the tables list it
            if (lang.nocase && w.size() <= low.size()) {
                for (std::size_t q = 0; q < w.size(); ++q) low[q] = (w[q] >= 'A' && w[q] <= 'Z') ? static_cast<char>(w[q] + 32) : w[q];
                key = std::string_view{low.data(), w.size()};
            }
            Tok k = classify(lang, key);
            // (CSS: `top: 0` sets the property, though top is a value's word too)
            if (k != Tok::text && lang.selectors && j < n && s[j] == ':' && !in_selector(i)) k = Tok::property;
            if (k != Tok::text) {
                if (lang.def_names) {
                    if (k == Tok::keyword) introduced = introduces(key);
                    else if (k != Tok::special) introduced = 0;   // (def self.name)
                }
            }
            else if (lang.bang_macros && j < n && s[j] == '!') { k = Tok::macro; ++j; }
            else if (introduced == 1 && j < n && s[j] == '.') {}   // function M.name: M is whose it is
            else if (introduced) { k = introduced == 1 ? Tok::function : Tok::type; introduced = 0; }
            // (the name after (( is a binding's, (let ((x 1)) ...), not what is called)
            else if (lang.paren_heads && i > 0 && s[i - 1] == '(' && !(i > 1 && s[i - 2] == '(')) k = Tok::function;
            else if (lang.key_colon && j < n && s[j] == ':' && !in_selector(i)) k = Tok::property;
            else if (!lang.paren_heads && (lang.juxtaposed ? (j < n && s[j] == '(') : next_non_space(j) == '(')) k = Tok::function;
            else if (lang.members && (after_dot(i) || (i >= 2 && s.substr(i - 2, 2) == "->"))) k = Tok::property;
            else if (lang.capitalized_types && w[0] >= 'A' && w[0] <= 'Z') {
                const bool all_caps = w.size() > 1 && std::all_of(w.begin(), w.end(), [](char ch) {
                    return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
                });
                k = all_caps ? Tok::constant : Tok::type;
            }
            emit(i, j, k);
            i = j;
            continue;
        }

        // operators and punctuation, one run each
        constexpr std::string_view ops = "+-*/%=<>!&|^~?:";
        constexpr std::string_view puncts = "(){}[];,.";
        if (lang.backslash_names && c == '\\') {
            std::size_t j = i + 1;
            while (j < n && ((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z') || s[j] == '@')) ++j;
            if (j == i + 1) { i = std::min(n, i + 2); continue; }   // \% \\ \{: the character, not a comment or a bracket
            emit(i, j, Tok::keyword); i = j;
            continue;
        }
        if (c != '.' || introduced != 1) introduced = 0;   // (def self.name)
        if (ops.find(static_cast<char>(c)) != std::string_view::npos) {
            std::size_t j = i + 1;
            while (j < n && ops.find(s[j]) != std::string_view::npos && !starts(j, lang.line_comment) &&
                   !starts(j, lang.line_comment2) && !starts(j, lang.block_open) && !starts(j, lang.block_open2) &&
                   !(lang.slash_regex && s[j] == '/' && s[j - 1] != '<' && s[j - 1] != '>'))   // !/re/.test(x)
                ++j;
            emit(i, j, Tok::op); i = j; continue;
        }
        if (puncts.find(static_cast<char>(c)) != std::string_view::npos) { emit(i, i + 1, Tok::punct); ++i; continue; }
        // anything else (UTF-8 lead bytes are ident_start; this is stray ASCII)
        emit(i, i + 1, Tok::text);
        ++i;
    }
    return st;
}

/// Per-line start states, kept warm across edits. Lives inside the editor
/// model; view() reads through it, so it is `mutable` derived data like
/// ScrollState's measurements.
class SyntaxCache {
  public:
    /// Lines from `line` on must be relexed.
    void invalidate_from(int line) noexcept { valid_ = std::min(valid_, std::max(line, 0)); }
    void reset() noexcept { valid_ = 0; states_.clear(); }

    /// The state line `line` starts in, computing (and caching) every state
    /// above it that is stale.
    LineState state_at(const Language& lang, const auto& lines, int line) const {
        if (lang_ != &lang) { lang_ = &lang; valid_ = 0; }
        line = std::clamp(line, 0, static_cast<int>(lines.size()));
        if (states_.size() < lines.size() + 1) { states_.resize(lines.size() + 1); depth_.resize(lines.size() + 1); }
        if (valid_ == 0) { states_[0] = LineState{}; depth_[0] = 0; }
        std::vector<Span> scratch;
        while (valid_ < line) {
            scratch.clear();
            const auto& text = lines[static_cast<std::size_t>(valid_)];
            const auto v = static_cast<std::size_t>(valid_);
            states_[v + 1] = highlight_line(lang, text, states_[v], scratch);
            depth_[v + 1] = depth_after(text, scratch, depth_[v]);
            ++valid_;
        }
        return states_[static_cast<std::size_t>(line)];
    }

    /// The bracket nesting depth at the START of line `line`, counting only
    /// brackets that are code (not in strings or comments). Kept in the SAME
    /// pass as the lexer states: each line is lexed once for both, so a jump
    /// to the end of a 100k-line file lexes the file once, not twice with a
    /// vector allocated per line (that second pass was a 100 ms first frame).
    int depth_at(const Language& lang, const auto& lines, int line) const {
        line = std::clamp(line, 0, static_cast<int>(lines.size()));
        (void)state_at(lang, lines, line);
        return depth_[static_cast<std::size_t>(line)];
    }

    /// Lex up to `n` more lines ahead of what is cached. True when the whole
    /// text is cached: then a jump anywhere draws without lexing. Driven in
    /// slices from update() while the editor is idle, so the cost of a cold
    /// 100k-line file is paid in the background, a few ms a step, instead of
    /// in the first frame that shows its end.
    bool warm(const Language& lang, const auto& lines, int n) const {
        if (lang_ != &lang) { (void)state_at(lang, lines, 0); }
        const int size = static_cast<int>(lines.size());
        (void)state_at(lang, lines, std::min(size, valid_ + std::max(n, 1)));
        return valid_ >= size;
    }
    [[nodiscard]] bool warm_for(const Language& lang, std::size_t line_count) const noexcept {
        return lang_ == &lang && valid_ >= static_cast<int>(line_count);
    }

    /// `depth` after line `s`, whose spans are `sp` (the code_brackets rule).
    static int depth_after(const std::string& s, const std::vector<Span>& sp, int depth) noexcept {
        std::size_t k = 0;
        for (std::size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            const bool open = c == '(' || c == '[' || c == '{';
            if (!open && c != ')' && c != ']' && c != '}') continue;
            while (k < sp.size() && sp[k].end <= i) ++k;
            const bool inside = k < sp.size() && sp[k].start <= i && (sp[k].kind == Tok::string || sp[k].kind == Tok::comment);
            if (!inside) depth = std::max(0, depth + (open ? 1 : -1));
        }
        return depth;
    }

    /// Spans of one line.
    std::vector<Span> spans(const Language& lang, const auto& lines, int line) const {
        std::vector<Span> out;
        if (line < 0 || line >= static_cast<int>(lines.size())) return out;
        highlight_line(lang, lines[static_cast<std::size_t>(line)], state_at(lang, lines, line), out);
        return out;
    }

  private:
    mutable std::vector<LineState> states_;
    mutable std::vector<int>       depth_;   ///< bracket depth at the start of each line (states_'s pass)
    mutable int                    valid_ = 0;
    mutable const Language*        lang_ = nullptr;
};

// ── outline ─────────────────────────────────────────────────────────────

struct Symbol {
    std::string name;
    std::string kind;    ///< "fn", "struct", "class", ...
    int         line = 0;
    int         depth = 0;
};

/// One line of the outline: lexes `s` starting in `st`, appends its symbol
/// (at most one) to `out`, returns the state the next line starts in.
inline LineState outline_line(const Language& lang, const std::string& s, LineState st, std::vector<Span>& spans,
                              std::size_t li, int tab_width, std::vector<Symbol>& out);

/// Top-level-ish symbols, by lexing each line and looking for an introducing
/// keyword (`fn`, `class`, `def`, ...) or, in C++, a function defined at the
/// start of a line. A heuristic; good enough for breadcrumbs and Go to
/// Symbol, and costs one lex per line.
[[nodiscard]] inline std::vector<Symbol> outline(const Language& lang, const auto& lines,
                                                 int tab_width = 4) {
    std::vector<Symbol> out;
    LineState st{};
    std::vector<Span> spans;
    for (std::size_t li = 0; li < lines.size(); ++li) st = outline_line(lang, lines[li], st, spans, li, tab_width, out);
    return out;
}

inline LineState outline_line(const Language& lang, const std::string& s, LineState st, std::vector<Span>& spans,
                              std::size_t li, int tab_width, std::vector<Symbol>& out) {
    static constexpr std::array<std::string_view, 19> introducers{
        "fn", "struct", "enum", "trait", "impl", "mod", "class", "def", "function", "interface",
        "type", "namespace", "union", "func", "concept", "module", "package", "const", "macro"};
    {
        spans.clear();
        const LineState before = st;
        st = highlight_line(lang, s, st, spans);
        if (before.block_comment || before.string || spans.empty()) return st;
        int indent = 0;
        for (char ch : s) { if (ch == ' ') ++indent; else if (ch == '\t') indent += tab_width; else break; }
        const int depth = indent / std::max(tab_width, 1);
        if (depth > 2) return st;
        for (std::size_t k = 0; k < spans.size(); ++k) {
            const auto w = std::string_view{s}.substr(spans[k].start, spans[k].end - spans[k].start);
            if (spans[k].kind == Tok::keyword &&
                std::find(introducers.begin(), introducers.end(), w) != introducers.end()) {
                if (w == "const" && lang.name != "TypeScript") continue;
                // `using namespace x;` and `struct Foo;` declare nothing you would jump to
                const auto word_at = [&](std::size_t q) {
                    return std::string_view{s}.substr(spans[q].start, spans[q].end - spans[q].start);
                };
                if (k > 0 && spans[k - 1].kind == Tok::keyword && word_at(k - 1) == "using") break;
                if (lang.name == "C++" && w != "namespace") {   // `struct Foo;` (Rust's `struct Unit;` IS a definition)
                    const auto tail = s.find_last_not_of(" \t");
                    if (tail != std::string::npos && s[tail] == ';' && s.find('{') == std::string::npos) break;
                }
                for (std::size_t q = k + 1; q < spans.size(); ++q) {
                    const auto kind = spans[q].kind;
                    if (kind == Tok::text || kind == Tok::type || kind == Tok::function || kind == Tok::constant) {
                        out.push_back(Symbol{std::string{s.substr(spans[q].start, spans[q].end - spans[q].start)},
                                             std::string{w}, static_cast<int>(li), depth});
                        break;
                    }
                    if (kind == Tok::punct) break;
                }
                break;
            }
            // C++/C: `ret name(args) {` at the start of a line or one level in.
            if (lang.name == "C++" && spans[k].kind == Tok::function && depth <= 1) {
                const auto tail = s.find_last_not_of(" \t");
                const char last = tail == std::string::npos ? '\0' : s[tail];
                const bool control = spans[0].kind == Tok::keyword &&
                    (std::string_view{s}.substr(spans[0].start, spans[0].end - spans[0].start) == "return" ||
                     std::string_view{s}.substr(spans[0].start, spans[0].end - spans[0].start) == "if" ||
                     std::string_view{s}.substr(spans[0].start, spans[0].end - spans[0].start) == "while" ||
                     std::string_view{s}.substr(spans[0].start, spans[0].end - spans[0].start) == "for");
                if (k > 0 && last != ';' && last != ',' && !control) {
                    out.push_back(Symbol{std::string{w}, "fn", static_cast<int>(li), depth});
                }
                break;
            }
        }
    }
    return st;
}

}  // namespace mayag::editor
