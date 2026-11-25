#include "emulator/cpu/Assembler.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <functional>
#include <optional>

#include "emulator/cpu/Isa.h"
#include "emulator/memory/GuestMemory.h"
#include "emulator/system/Abi.h"

namespace ps5v::emu::pvx {
namespace {

constexpr std::size_t kMaxErrors = 100;
constexpr uint64_t kMaxSectionSize = kMaxSegmentSize;

// --- Small string helpers -------------------------------------------------------
std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

bool isIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool isIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

bool isIdentifier(std::string_view s) {
    if (s.empty() || !isIdentStart(s.front())) return false;
    return std::all_of(s.begin(), s.end(), isIdentChar);
}

// Decodes one escape sequence after a backslash. Returns false if unknown.
bool decodeEscape(char c, char& out) {
    switch (c) {
        case 'n': out = '\n'; return true;
        case 't': out = '\t'; return true;
        case 'r': out = '\r'; return true;
        case '0': out = '\0'; return true;
        case '\\': out = '\\'; return true;
        case '\'': out = '\''; return true;
        case '"': out = '"'; return true;
        default: return false;
    }
}

// Parses a "..." literal (the whole operand). Returns nullopt on syntax error.
std::optional<std::string> parseStringLiteral(std::string_view s) {
    s = trim(s);
    if (s.size() < 2 || s.front() != '"' || s.back() != '"') return std::nullopt;
    std::string out;
    for (std::size_t i = 1; i + 1 < s.size(); ++i) {
        char c = s[i];
        if (c == '\\') {
            if (i + 2 >= s.size()) return std::nullopt;
            if (!decodeEscape(s[++i], c)) return std::nullopt;
        } else if (c == '"') {
            return std::nullopt;
        }
        out.push_back(c);
    }
    return out;
}

std::optional<unsigned> parseRegister(std::string_view s) {
    s = trim(s);
    const std::string u = upper(s);
    if (u == "SP") return kStackPointer;
    if (u.size() < 2 || u.size() > 3 || u[0] != 'R') return std::nullopt;
    unsigned v = 0;
    for (std::size_t i = 1; i < u.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(u[i]))) return std::nullopt;
        v = v * 10 + static_cast<unsigned>(u[i] - '0');
    }
    if (u.size() == 3 && u[1] == '0') return std::nullopt;  // reject "r01"
    return v < kRegisterCount ? std::optional<unsigned>(v) : std::nullopt;
}

std::optional<unsigned> parseControlRegister(std::string_view s) {
    const std::string u = upper(trim(s));
    if (u.size() == 3 && u[0] == 'C' && u[1] == 'R' && std::isdigit(static_cast<unsigned char>(u[2]))) {
        const unsigned v = static_cast<unsigned>(u[2] - '0');
        if (v < kControlRegisterCount) return v;
    }
    return std::nullopt;
}

// Splits operands on top-level commas (ignores commas in [], (), quotes).
std::vector<std::string> splitOperands(std::string_view s) {
    std::vector<std::string> out;
    s = trim(s);
    if (s.empty()) return out;
    int depth = 0;
    bool inString = false;
    bool inChar = false;
    std::size_t start = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if ((inString || inChar) && c == '\\') {
            ++i;
            continue;
        }
        if (inString) {
            if (c == '"') inString = false;
            continue;
        }
        if (inChar) {
            if (c == '\'') inChar = false;
            continue;
        }
        if (c == '"') inString = true;
        else if (c == '\'') inChar = true;
        else if (c == '[' || c == '(') ++depth;
        else if (c == ']' || c == ')') --depth;
        else if (c == ',' && depth == 0) {
            out.emplace_back(trim(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    out.emplace_back(trim(s.substr(start)));
    return out;
}

// Removes ';' and '//' comments that are not inside string/char literals.
std::string_view stripComment(std::string_view s) {
    bool inString = false;
    bool inChar = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if ((inString || inChar) && c == '\\') {
            ++i;
            continue;
        }
        if (inString) {
            if (c == '"') inString = false;
            continue;
        }
        if (inChar) {
            if (c == '\'') inChar = false;
            continue;
        }
        if (c == '"') inString = true;
        else if (c == '\'') inChar = true;
        else if (c == ';') return s.substr(0, i);
        else if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') return s.substr(0, i);
    }
    return s;
}

// --- Expression evaluation ----------------------------------------------------------
// Values are 64-bit; arithmetic wraps (done in uint64_t to avoid signed overflow UB).
class ExprParser {
public:
    using Lookup = std::function<std::optional<int64_t>(std::string_view)>;

    ExprParser(std::string_view text, Lookup lookup, std::optional<int64_t> dot)
        : s_(text), lookup_(std::move(lookup)), dot_(dot) {}

    std::optional<int64_t> parse(std::string& error, bool& undefined) {
        const int64_t v = parseOr();
        skipSpace();
        if (error_.empty() && pos_ != s_.size()) error_ = std::format("caractere inattendu '{}' dans l'expression", s_[pos_]);
        error = error_;
        undefined = undefined_;
        if (!error_.empty()) return std::nullopt;
        return v;
    }

private:
    static int64_t wrap(uint64_t v) { return static_cast<int64_t>(v); }
    static uint64_t u(int64_t v) { return static_cast<uint64_t>(v); }

    void skipSpace() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    bool accept(std::string_view tok) {
        skipSpace();
        if (s_.substr(pos_, tok.size()) == tok) {
            pos_ += tok.size();
            return true;
        }
        return false;
    }
    void fail(std::string msg) {
        if (error_.empty()) error_ = std::move(msg);
    }

    int64_t parseOr() {
        int64_t v = parseXor();
        while (error_.empty() && accept("|")) v = wrap(u(v) | u(parseXor()));
        return v;
    }
    int64_t parseXor() {
        int64_t v = parseAnd();
        while (error_.empty() && accept("^")) v = wrap(u(v) ^ u(parseAnd()));
        return v;
    }
    int64_t parseAnd() {
        int64_t v = parseShift();
        while (error_.empty() && accept("&")) v = wrap(u(v) & u(parseShift()));
        return v;
    }
    int64_t parseShift() {
        int64_t v = parseAdd();
        while (error_.empty()) {
            if (accept("<<")) v = wrap(u(v) << (u(parseAdd()) & 63));
            else if (accept(">>")) v = wrap(u(v) >> (u(parseAdd()) & 63));
            else break;
        }
        return v;
    }
    int64_t parseAdd() {
        int64_t v = parseMul();
        while (error_.empty()) {
            if (accept("+")) v = wrap(u(v) + u(parseMul()));
            else if (accept("-")) v = wrap(u(v) - u(parseMul()));
            else break;
        }
        return v;
    }
    int64_t parseMul() {
        int64_t v = parseUnary();
        while (error_.empty()) {
            if (accept("*")) {
                v = wrap(u(v) * u(parseUnary()));
            } else if (accept("/") || accept("%")) {
                const bool isDiv = s_[pos_ - 1] == '/';
                const int64_t rhs = parseUnary();
                if (rhs == 0) {
                    if (!undefined_) fail("division par zero dans l'expression");
                    return 0;
                }
                if (v == INT64_MIN && rhs == -1) return isDiv ? v : 0;
                v = isDiv ? v / rhs : v % rhs;
            } else {
                break;
            }
        }
        return v;
    }
    int64_t parseUnary() {
        if (accept("-")) return wrap(0 - u(parseUnary()));
        if (accept("~")) return wrap(~u(parseUnary()));
        if (accept("+")) return parseUnary();
        return parsePrimary();
    }
    int64_t parsePrimary() {
        skipSpace();
        if (pos_ >= s_.size()) {
            fail("expression incomplete");
            return 0;
        }
        const char c = s_[pos_];
        if (c == '(') {
            ++pos_;
            const int64_t v = parseOr();
            if (!accept(")")) fail("')' manquante");
            return v;
        }
        if (c == '\'') return parseChar();
        if (std::isdigit(static_cast<unsigned char>(c))) return parseNumber();
        if (c == '.' && (pos_ + 1 >= s_.size() || !isIdentChar(s_[pos_ + 1]))) {
            ++pos_;
            if (!dot_) {
                undefined_ = true;
                return 0;
            }
            return *dot_;
        }
        if (isIdentStart(c)) {
            const std::size_t start = pos_;
            while (pos_ < s_.size() && isIdentChar(s_[pos_])) ++pos_;
            const std::string_view name = s_.substr(start, pos_ - start);
            if (parseRegister(name)) {
                fail(std::format("registre '{}' utilise comme valeur immediate", name));
                return 0;
            }
            if (auto v = lookup_(name)) return *v;
            undefined_ = true;
            undefinedName_ = std::string(name);
            return 0;
        }
        fail(std::format("caractere inattendu '{}'", c));
        return 0;
    }
    int64_t parseChar() {
        ++pos_;  // opening quote
        if (pos_ >= s_.size()) {
            fail("caractere litteral incomplet");
            return 0;
        }
        char c = s_[pos_++];
        if (c == '\\') {
            if (pos_ >= s_.size() || !decodeEscape(s_[pos_++], c)) {
                fail("sequence d'echappement invalide");
                return 0;
            }
        }
        if (pos_ >= s_.size() || s_[pos_] != '\'') {
            fail("apostrophe fermante manquante");
            return 0;
        }
        ++pos_;
        return static_cast<unsigned char>(c);
    }
    int64_t parseNumber() {
        int base = 10;
        if (s_[pos_] == '0' && pos_ + 1 < s_.size()) {
            const char p = static_cast<char>(std::tolower(static_cast<unsigned char>(s_[pos_ + 1])));
            if (p == 'x') base = 16;
            if (p == 'b') base = 2;
            if (base != 10) pos_ += 2;
        }
        uint64_t v = 0;
        std::size_t digits = 0;
        while (pos_ < s_.size()) {
            const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(s_[pos_])));
            if (ch == '_') {
                ++pos_;
                continue;
            }
            int d = -1;
            if (ch >= '0' && ch <= '9') d = ch - '0';
            else if (ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
            if (d < 0 || d >= base) break;
            const uint64_t prev = v;
            v = v * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
            if (v / static_cast<uint64_t>(base) != prev && base == 10) {
                fail("constante numerique trop grande");
                return 0;
            }
            ++digits;
            ++pos_;
        }
        if (digits == 0) fail("nombre mal forme");
        if (pos_ < s_.size() && isIdentChar(s_[pos_])) fail("nombre mal forme");
        return wrap(v);
    }

    std::string_view s_;
    Lookup lookup_;
    std::optional<int64_t> dot_;
    std::size_t pos_ = 0;
    std::string error_;
    bool undefined_ = false;
    std::string undefinedName_;

public:
    [[nodiscard]] const std::string& undefinedName() const { return undefinedName_; }
};

// --- Assembler ---------------------------------------------------------------------
enum class SectionId : uint8_t { Text = 0, Data = 1 };

struct Section {
    uint64_t base = 0;
    bool hasOrg = false;
    uint64_t size = 0;
    std::vector<uint8_t> bytes;
};

struct SourceLine {
    std::size_t number = 0;
    std::vector<std::string> labels;
    std::string mnemonic;  // instruction or directive (may be empty)
    std::string operandText;
};

class Assembler {
public:
    AssemblyResult run(std::string_view source);

private:
    void parseLines(std::string_view source);
    void processLine(const SourceLine& line);
    void processDirective(const std::string& dir, const std::vector<std::string>& ops);
    void processInstruction(const std::string& mnem, const std::vector<std::string>& ops);
    void encodeOp(const OpInfo& info, const std::vector<std::string>& ops);

    void error(std::string message) {
        if (errors_.size() < kMaxErrors) errors_.push_back({currentLine_, std::move(message)});
    }
    Section& section() { return sections_[static_cast<int>(current_)]; }
    [[nodiscard]] uint64_t currentAddress() { return section().base + section().size; }

    void emitBytes(const uint8_t* data, std::size_t n);
    void emit32(uint32_t word);
    void emitValue(uint64_t value, unsigned size);

    // Evaluates an expression. Pass 1: unresolved symbols yield nullopt
    // silently unless `required`. Pass 2: unresolved symbols are errors.
    std::optional<int64_t> eval(std::string_view text, bool required = false);
    std::optional<unsigned> reg(const std::string& text);
    bool expectOperands(const std::vector<std::string>& ops, std::size_t n, std::string_view mnem);

    std::vector<SourceLine> lines_;
    Section sections_[2];
    SectionId current_ = SectionId::Text;
    int pass_ = 1;
    std::size_t currentLine_ = 0;

    std::map<std::string, std::pair<SectionId, uint64_t>> labelOffsets_;
    std::map<std::string, uint64_t> labels_;  // absolute addresses (after pass 1)
    std::map<std::string, int64_t> constants_;
    std::vector<AssemblyDiagnostic> errors_;
    std::string title_, author_, description_, entrySymbol_;
    std::size_t entryLine_ = 0;
};

void Assembler::parseLines(std::string_view source) {
    std::size_t number = 0;
    while (!source.empty() || number == 0) {
        const std::size_t nl = source.find('\n');
        std::string_view raw = source.substr(0, nl);
        source = (nl == std::string_view::npos) ? std::string_view{} : source.substr(nl + 1);
        ++number;
        std::string_view text = trim(stripComment(raw));
        SourceLine line;
        line.number = number;
        // Leading labels: "name:" (possibly several).
        while (true) {
            std::size_t i = 0;
            while (i < text.size() && isIdentChar(text[i])) ++i;
            if (i > 0 && i < text.size() && text[i] == ':' && isIdentStart(text[0])) {
                line.labels.emplace_back(text.substr(0, i));
                text = trim(text.substr(i + 1));
            } else {
                break;
            }
        }
        if (!text.empty()) {
            std::size_t i = 0;
            while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i]))) ++i;
            line.mnemonic = std::string(text.substr(0, i));
            line.operandText = std::string(trim(text.substr(i)));
        }
        if (!line.labels.empty() || !line.mnemonic.empty()) lines_.push_back(std::move(line));
        if (source.empty()) break;
    }
}

std::optional<int64_t> Assembler::eval(std::string_view text, bool required) {
    if (trim(text).empty()) {
        error("expression manquante");
        return std::nullopt;
    }
    const auto lookup = [this](std::string_view name) -> std::optional<int64_t> {
        if (auto it = constants_.find(std::string(name)); it != constants_.end()) return it->second;
        if (pass_ == 2) {
            if (auto it = labels_.find(std::string(name)); it != labels_.end()) return static_cast<int64_t>(it->second);
        }
        return std::nullopt;
    };
    std::optional<int64_t> dot;
    if (pass_ == 2) dot = static_cast<int64_t>(currentAddress());
    ExprParser parser(text, lookup, dot);
    std::string err;
    bool undefined = false;
    auto v = parser.parse(err, undefined);
    if (!err.empty()) {
        error(err);
        return std::nullopt;
    }
    if (undefined) {
        if (pass_ == 2 || required) {
            const std::string& name = parser.undefinedName();
            if (pass_ == 1 && !name.empty() && labelOffsets_.count(name)) {
                error(std::format("'{}' est une etiquette : non utilisable ici (valeur connue seulement apres la passe 1)", name));
            } else if (!name.empty()) {
                error(std::format("symbole indefini '{}'", name));
            } else {
                error("'.' n'est pas utilisable ici");
            }
        }
        return std::nullopt;
    }
    return v;
}

std::optional<unsigned> Assembler::reg(const std::string& text) {
    auto r = parseRegister(text);
    if (!r) error(std::format("registre attendu (r0..r15, sp), trouve '{}'", text));
    return r;
}

bool Assembler::expectOperands(const std::vector<std::string>& ops, std::size_t n, std::string_view mnem) {
    if (ops.size() != n) {
        error(std::format("{} attend {} operande(s), {} fourni(s)", mnem, n, ops.size()));
        return false;
    }
    return true;
}

void Assembler::emitBytes(const uint8_t* data, std::size_t n) {
    Section& s = section();
    if (s.size + n > kMaxSectionSize) {
        error("section trop grande");
        return;
    }
    if (pass_ == 2) s.bytes.insert(s.bytes.end(), data, data + n);
    s.size += n;
}

void Assembler::emit32(uint32_t word) {
    const uint8_t b[4] = {static_cast<uint8_t>(word), static_cast<uint8_t>(word >> 8),
                          static_cast<uint8_t>(word >> 16), static_cast<uint8_t>(word >> 24)};
    emitBytes(b, 4);
}

void Assembler::emitValue(uint64_t value, unsigned size) {
    uint8_t b[8];
    for (unsigned i = 0; i < size; ++i) b[i] = static_cast<uint8_t>(value >> (8 * i));
    emitBytes(b, size);
}

void Assembler::processLine(const SourceLine& line) {
    currentLine_ = line.number;
    for (const std::string& label : line.labels) {
        if (pass_ == 1) {
            if (predefinedSymbols().count(label) || constants_.count(label)) {
                error(std::format("'{}' est deja une constante", label));
            } else if (!labelOffsets_.emplace(label, std::make_pair(current_, section().size)).second) {
                error(std::format("etiquette '{}' definie plusieurs fois", label));
            }
        } else if (auto it = labels_.find(label); it != labels_.end() && it->second != currentAddress()) {
            error(std::format("erreur interne : l'etiquette '{}' a change d'adresse entre les passes", label));
        }
    }
    if (line.mnemonic.empty()) return;
    const std::vector<std::string> ops = splitOperands(line.operandText);
    if (line.mnemonic.front() == '.') {
        std::string dir = line.mnemonic;
        for (char& c : dir) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        processDirective(dir, ops);
    } else {
        processInstruction(upper(line.mnemonic), ops);
    }
}

void Assembler::processDirective(const std::string& dir, const std::vector<std::string>& ops) {
    if (dir == ".text" || dir == ".data") {
        if (!ops.empty()) error(std::format("{} ne prend pas d'operande", dir));
        current_ = dir == ".text" ? SectionId::Text : SectionId::Data;
        return;
    }
    if (dir == ".org") {
        if (!expectOperands(ops, 1, dir)) return;
        if (pass_ == 2) return;
        if (section().size != 0) {
            error(".org doit preceder tout contenu de la section");
            return;
        }
        if (auto v = eval(ops[0], true)) {
            // PVX-1 programs live in the experimental machine's 32-bit space.
            if (*v < static_cast<int64_t>(GuestMemory::kPageSize) || *v >= static_cast<int64_t>(GuestMemory::kLowLimit)) {
                error(std::format(".org 0x{:X} invalide (doit etre dans [0x1000, 4 GiB[)", *v));
            } else {
                section().base = static_cast<uint64_t>(*v);
                section().hasOrg = true;
            }
        }
        return;
    }
    if (dir == ".equ" || dir == ".set") {
        if (!expectOperands(ops, 2, dir)) return;
        if (pass_ == 2) return;
        const std::string name(trim(ops[0]));
        if (!isIdentifier(name)) {
            error(std::format("nom de constante invalide '{}'", name));
            return;
        }
        if (predefinedSymbols().count(name) || constants_.count(name) || labelOffsets_.count(name)) {
            error(std::format("'{}' est deja defini", name));
            return;
        }
        if (auto v = eval(ops[1], true)) constants_[name] = *v;
        return;
    }
    if (dir == ".entry") {
        if (!expectOperands(ops, 1, dir)) return;
        if (pass_ == 1) {
            entrySymbol_ = std::string(trim(ops[0]));
            entryLine_ = currentLine_;
        }
        return;
    }
    if (dir == ".title" || dir == ".author" || dir == ".description") {
        if (!expectOperands(ops, 1, dir)) return;
        auto text = parseStringLiteral(ops[0]);
        if (!text) {
            error(std::format("{} attend une chaine entre guillemets", dir));
            return;
        }
        if (text->size() > kMaxMetadataLength) {
            error(std::format("{} trop long", dir));
            return;
        }
        if (pass_ == 1) (dir == ".title" ? title_ : dir == ".author" ? author_ : description_) = *text;
        return;
    }
    if (dir == ".align") {
        if (!expectOperands(ops, 1, dir)) return;
        auto v = eval(ops[0], true);
        if (!v) return;
        if (*v <= 0 || *v > 4096 || (*v & (*v - 1)) != 0) {
            error(".align attend une puissance de deux entre 1 et 4096");
            return;
        }
        const uint64_t align = static_cast<uint64_t>(*v);
        while (section().size % align != 0) emitValue(0, 1);
        return;
    }
    if (dir == ".space" || dir == ".zero") {
        if (ops.empty() || ops.size() > 2) {
            error(".space attend N[, valeur]");
            return;
        }
        auto n = eval(ops[0], true);
        if (!n) return;
        if (*n < 0 || static_cast<uint64_t>(*n) > kMaxSectionSize) {
            error(".space : taille invalide");
            return;
        }
        int64_t fill = 0;
        if (ops.size() == 2) {
            auto f = eval(ops[1], true);
            if (!f) return;
            if (*f < -128 || *f > 255) error(".space : valeur de remplissage hors d'un octet");
            fill = *f;
        }
        const std::vector<uint8_t> bytes(static_cast<std::size_t>(*n), static_cast<uint8_t>(fill));
        emitBytes(bytes.data(), bytes.size());
        return;
    }
    if (dir == ".ascii" || dir == ".asciz" || dir == ".string") {
        if (ops.empty()) {
            error(std::format("{} attend au moins une chaine", dir));
            return;
        }
        for (const std::string& op : ops) {
            auto text = parseStringLiteral(op);
            if (!text) {
                error(std::format("{} : chaine mal formee {}", dir, op));
                return;
            }
            emitBytes(reinterpret_cast<const uint8_t*>(text->data()), text->size());
            if (dir != ".ascii") emitValue(0, 1);
        }
        return;
    }
    struct DataDir {
        const char* name;
        unsigned size;
    };
    static constexpr DataDir kData[] = {{".byte", 1}, {".half", 2}, {".word", 4}, {".dword", 8}, {".quad", 8}};
    for (const DataDir& d : kData) {
        if (dir != d.name) continue;
        if (ops.empty()) {
            error(std::format("{} attend au moins une valeur", dir));
            return;
        }
        for (const std::string& op : ops) {
            uint64_t value = 0;
            if (pass_ == 2) {
                auto v = eval(op);
                if (!v) {
                    emitValue(0, d.size);
                    continue;
                }
                if (d.size < 8) {
                    const int64_t lo = -(int64_t{1} << (d.size * 8 - 1));
                    const int64_t hi = (int64_t{1} << (d.size * 8)) - 1;
                    if (*v < lo || *v > hi) error(std::format("{} : valeur {} hors limites", dir, *v));
                }
                value = static_cast<uint64_t>(*v);
            }
            emitValue(value, d.size);
        }
        return;
    }
    error(std::format("directive inconnue '{}'", dir));
}

void Assembler::processInstruction(const std::string& mnem, const std::vector<std::string>& ops) {
    if (current_ != SectionId::Text) {
        error(std::format("instruction '{}' dans .data : les instructions doivent etre en .text", mnem));
        return;
    }
    // Pseudo-instructions with a fixed size (so pass 1 knows their length).
    if (mnem == "LA" || mnem == "LI32" || mnem == "LI64") {
        if (!expectOperands(ops, 2, mnem)) return;
        const bool wide = mnem == "LI64";
        if (pass_ == 1) {
            section().size += wide ? 24 : 8;
            return;
        }
        auto rd = reg(ops[0]);
        auto v = eval(ops[1]);
        uint64_t value = v ? static_cast<uint64_t>(*v) : 0;
        if (v && !wide && (*v < 0 || *v > 0xFFFFFFFFLL)) {
            error(std::format("{} : valeur {} hors de [0, 0xFFFFFFFF] (utiliser LI64)", mnem, *v));
        }
        const unsigned r = rd.value_or(0);
        if (!wide) {
            emit32(encode(op::LUI, r, 0, static_cast<uint32_t>((value >> 16) & 0xFFFF)));
            emit32(encode(op::ORI, r, r, static_cast<uint32_t>(value & 0xFFFF)));
        } else {
            emit32(encode(op::LUI, r, 0, static_cast<uint32_t>((value >> 48) & 0xFFFF)));
            emit32(encode(op::ORI, r, r, static_cast<uint32_t>((value >> 32) & 0xFFFF)));
            emit32(encode(op::SHLI, r, r, 16));
            emit32(encode(op::ORI, r, r, static_cast<uint32_t>((value >> 16) & 0xFFFF)));
            emit32(encode(op::SHLI, r, r, 16));
            emit32(encode(op::ORI, r, r, static_cast<uint32_t>(value & 0xFFFF)));
        }
        return;
    }
    const OpInfo* info = opInfoByMnemonic(mnem);
    if (!info) {
        error(std::format("instruction inconnue '{}'", mnem));
        return;
    }
    if (pass_ == 1) {
        section().size += 4;
        return;
    }
    encodeOp(*info, ops);
}

void Assembler::encodeOp(const OpInfo& info, const std::vector<std::string>& ops) {
    const std::string mnem(info.mnemonic);
    const uint64_t pc = currentAddress();
    uint32_t word = encode(info.opcode);

    auto immField = [&](const std::string& text, bool isUnsigned, int64_t maxUnsigned = 0xFFFF) -> uint32_t {
        auto v = eval(text);
        if (!v) return 0;
        if (isUnsigned ? (*v < 0 || *v > maxUnsigned) : (*v < -32768 || *v > 32767)) {
            error(std::format("{} : valeur immediate {} hors limites ({})", mnem, *v,
                              isUnsigned ? std::format("0..{}", maxUnsigned) : std::string("-32768..32767")));
            return 0;
        }
        return static_cast<uint32_t>(static_cast<uint64_t>(*v) & 0xFFFF);
    };
    auto parseMem = [&](const std::string& text, unsigned& base, uint32_t& off) {
        const std::string_view t = trim(text);
        if (t.size() < 3 || t.front() != '[' || t.back() != ']') {
            error(std::format("{} : operande memoire [reg + deplacement] attendu, trouve '{}'", mnem, text));
            return false;
        }
        const std::string_view inner = trim(t.substr(1, t.size() - 2));
        std::size_t i = 0;
        while (i < inner.size() && isIdentChar(inner[i])) ++i;
        auto r = reg(std::string(inner.substr(0, i)));
        if (!r) return false;
        base = *r;
        const std::string_view rest = trim(inner.substr(i));
        off = 0;
        if (!rest.empty()) {
            if (rest.front() != '+' && rest.front() != '-') {
                error(std::format("{} : '+' ou '-' attendu apres le registre de base", mnem));
                return false;
            }
            off = immField("0" + std::string(rest), false);
        }
        return true;
    };
    auto branchOffset = [&](const std::string& text, int64_t limit) -> int64_t {
        auto target = eval(text);
        if (!target) return 0;
        const int64_t delta = *target - static_cast<int64_t>(pc + 4);
        if (delta % 4 != 0) {
            error(std::format("{} : cible 0x{:X} non alignee sur 4 octets", mnem, *target));
            return 0;
        }
        const int64_t words = delta / 4;
        if (words < -limit || words >= limit) {
            error(std::format("{} : cible 0x{:X} trop lointaine", mnem, *target));
            return 0;
        }
        return words;
    };

    switch (info.format) {
        case Format::None:
            expectOperands(ops, 0, mnem);
            break;
        case Format::Rd:
        case Format::Rs:
            if (expectOperands(ops, 1, mnem)) word = encode(info.opcode, reg(ops[0]).value_or(0));
            break;
        case Format::RdRs:
            if (expectOperands(ops, 2, mnem)) word = encode(info.opcode, reg(ops[0]).value_or(0), reg(ops[1]).value_or(0));
            break;
        case Format::RdRsRt:
            if (expectOperands(ops, 3, mnem)) {
                word = encodeR(info.opcode, reg(ops[0]).value_or(0), reg(ops[1]).value_or(0), reg(ops[2]).value_or(0));
            }
            break;
        case Format::RdImm:
            if (expectOperands(ops, 2, mnem)) {
                const unsigned rd = reg(ops[0]).value_or(0);
                word = encode(info.opcode, rd, 0, immField(ops[1], info.unsignedImm));
            }
            break;
        case Format::RdRsImm:
            if (expectOperands(ops, 3, mnem)) {
                const bool shift = info.opcode == op::SHLI || info.opcode == op::SHRI || info.opcode == op::SARI;
                const unsigned rd = reg(ops[0]).value_or(0);
                const unsigned rs = reg(ops[1]).value_or(0);
                word = encode(info.opcode, rd, rs, immField(ops[2], info.unsignedImm, shift ? 63 : 0xFFFF));
            }
            break;
        case Format::Load:
        case Format::Store:
            if (expectOperands(ops, 2, mnem)) {
                const unsigned ra = reg(ops[0]).value_or(0);
                unsigned base = 0;
                uint32_t off = 0;
                if (parseMem(ops[1], base, off)) word = encode(info.opcode, ra, base, off);
            }
            break;
        case Format::Branch:
            if (expectOperands(ops, 3, mnem)) {
                const unsigned ra = reg(ops[0]).value_or(0);
                const unsigned rb = reg(ops[1]).value_or(0);
                const int64_t off = branchOffset(ops[2], 1 << 15);
                word = encode(info.opcode, ra, rb, static_cast<uint32_t>(static_cast<uint64_t>(off) & 0xFFFF));
            }
            break;
        case Format::Jump:
            if (expectOperands(ops, 1, mnem)) {
                word = encodeJ(info.opcode, static_cast<int32_t>(branchOffset(ops[0], 1 << 23)));
            }
            break;
        case Format::Imm16:
            if (expectOperands(ops, 1, mnem)) word = encode(info.opcode, 0, 0, immField(ops[0], true));
            break;
        case Format::Atomic:
            if (expectOperands(ops, 3, mnem)) {
                const unsigned rd = reg(ops[0]).value_or(0);
                const unsigned rv = reg(ops[1]).value_or(0);
                unsigned base = 0;
                uint32_t off = 0;
                if (parseMem(ops[2], base, off)) {
                    if (off != 0) error(std::format("{} : l'operande memoire n'accepte pas de deplacement ([reg])", mnem));
                    word = encodeR(info.opcode, rd, base, rv);
                }
            }
            break;
        case Format::CrWrite:
        case Format::CrRead:
            if (expectOperands(ops, 2, mnem)) {
                const std::string& crText = info.format == Format::CrWrite ? ops[0] : ops[1];
                const std::string& regText = info.format == Format::CrWrite ? ops[1] : ops[0];
                std::optional<unsigned> cr = parseControlRegister(crText);
                if (!cr) {
                    if (auto v = eval(crText); v && *v >= 0 && *v < kControlRegisterCount) {
                        cr = static_cast<unsigned>(*v);
                    } else {
                        error(std::format("{} : registre de controle cr0..cr7 attendu", mnem));
                    }
                }
                const unsigned r = reg(regText).value_or(0);
                word = info.format == Format::CrWrite ? encode(info.opcode, cr.value_or(0), r)
                                                      : encode(info.opcode, r, cr.value_or(0));
            }
            break;
    }
    emit32(word);
}

AssemblyResult Assembler::run(std::string_view source) {
    constants_ = predefinedSymbols();
    parseLines(source);

    // Pass 1: sizes, labels, constants.
    pass_ = 1;
    sections_[0].base = abi::kDefaultLoadAddress;
    for (const SourceLine& line : lines_) processLine(line);

    Section& text = sections_[0];
    Section& data = sections_[1];
    if (!data.hasOrg) {
        data.base = (text.base + text.size + GuestMemory::kPageSize - 1) & ~(GuestMemory::kPageSize - 1);
        if (data.base == text.base) data.base += GuestMemory::kPageSize;
    }
    for (const auto& [name, loc] : labelOffsets_) {
        labels_[name] = sections_[static_cast<int>(loc.first)].base + loc.second;
    }

    AssemblyResult result;
    if (errors_.empty()) {
        // Pass 2: encoding.
        pass_ = 2;
        current_ = SectionId::Text;
        const uint64_t textSize = text.size;
        const uint64_t dataSize = data.size;
        text.size = 0;
        data.size = 0;
        for (const SourceLine& line : lines_) processLine(line);
        if (errors_.empty() && (text.size != textSize || data.size != dataSize)) {
            currentLine_ = 0;
            error("erreur interne : tailles de section differentes entre les passes");
        }
    }

    currentLine_ = entryLine_;
    uint64_t entry = text.base;
    if (!entrySymbol_.empty()) {
        if (auto it = labels_.find(entrySymbol_); it != labels_.end()) entry = it->second;
        else error(std::format(".entry : etiquette '{}' introuvable", entrySymbol_));
    } else if (auto it = labels_.find("_start"); it != labels_.end()) {
        entry = it->second;
    }
    currentLine_ = 0;
    if (text.size == 0) error("le programme ne contient aucune instruction (.text vide)");

    if (errors_.empty()) {
        ProgramImage& img = result.image;
        img.title = title_;
        img.author = author_;
        img.description = description_;
        img.entryPoint = entry;
        img.segments.push_back({text.base, text.bytes, text.size, perm::RX});
        if (data.size > 0) img.segments.push_back({data.base, data.bytes, data.size, perm::RW});
        if (std::string err = validateProgram(img); !err.empty()) error(err);
    }
    for (const auto& [name, addr] : labels_) result.symbols[name] = addr;
    for (const auto& [name, value] : constants_) {
        if (!predefinedSymbols().count(name)) result.symbols[name] = static_cast<uint64_t>(value);
    }
    result.errors = std::move(errors_);
    if (!result.ok()) result.image = {};
    return result;
}

}  // namespace

std::string AssemblyResult::errorReport(std::string_view sourceName) const {
    std::string out;
    for (const auto& e : errors) {
        out += e.line ? std::format("{}:{}: {}\n", sourceName, e.line, e.message)
                      : std::format("{}: {}\n", sourceName, e.message);
    }
    return out;
}

AssemblyResult assemble(std::string_view source) {
    Assembler assembler;
    return assembler.run(source);
}

const std::map<std::string, int64_t>& predefinedSymbols() {
    static const std::map<std::string, int64_t> symbols = [] {
        using namespace abi;
        auto i = [](uint64_t v) { return static_cast<int64_t>(v); };
        std::map<std::string, int64_t> m{
            {"RAM_BASE", i(kRamBase)},
            {"FB_BASE", i(kFramebufferBase)},
            {"FB_WIDTH", kFramebufferWidth},
            {"FB_HEIGHT", kFramebufferHeight},
            {"FB_STRIDE", kFramebufferWidth * 4},
            {"CONSOLE_DATA", i(kConsoleBase + kConsoleData)},
            {"CONSOLE_WRITTEN", i(kConsoleBase + kConsoleWritten)},
            {"TIMER_CTRL", i(kTimerBase + kTimerCtrl)},
            {"TIMER_PERIOD", i(kTimerBase + kTimerPeriod)},
            {"TIMER_COUNT", i(kTimerBase + kTimerCount)},
            {"TIMER_ENABLE", i(kTimerCtrlEnable)},
            {"TIMER_IRQ", i(kTimerCtrlIrq)},
            {"TIMER_PERIODIC", i(kTimerCtrlPeriodic)},
            {"INTC_PENDING", i(kIntcBase + 0x00)},
            {"INTC_MASK", i(kIntcBase + 0x08)},
            {"INTC_ACK", i(kIntcBase + 0x10)},
            {"VIDEO_CTRL", i(kVideoBase + kVideoCtrl)},
            {"VIDEO_FRAME_COUNT", i(kVideoBase + kVideoFrameCount)},
            {"VIDEO_WIDTH", i(kVideoBase + kVideoWidth)},
            {"VIDEO_HEIGHT", i(kVideoBase + kVideoHeight)},
            {"VIDEO_FB_ADDR", i(kVideoBase + kVideoFbAddr)},
            {"VIDEO_DISPLAY", i(kVideoCtrlDisplay)},
            {"VIDEO_VSYNC_IRQ", i(kVideoCtrlVsyncIrq)},
            {"INPUT_BUTTONS", i(kInputBase + kInputButtons)},
            {"INPUT_LX", i(kInputBase + kInputLeftX)},
            {"INPUT_LY", i(kInputBase + kInputLeftY)},
            {"INPUT_RX", i(kInputBase + kInputRightX)},
            {"INPUT_RY", i(kInputBase + kInputRightY)},
            {"INPUT_L2", i(kInputBase + kInputL2)},
            {"INPUT_R2", i(kInputBase + kInputR2)},
            {"INPUT_CONNECTED", i(kInputBase + kInputConnected)},
            {"SYSINFO_RAM_SIZE", i(kSysInfoBase + kSysRamSize)},
            {"SYSINFO_CPU_HZ", i(kSysInfoBase + kSysCpuHz)},
            {"SYSINFO_CYCLES", i(kSysInfoBase + kSysCycles)},
            {"SYSINFO_REFRESH_HZ", i(kSysInfoBase + kSysRefreshHz)},
            {"SYSINFO_CORE_COUNT", i(kSysInfoBase + kSysCoreCount)},
            {"SMP_CORE_COUNT", i(kSmpBase + kSmpCoreCount)},
            {"SMP_START_PC", i(kSmpBase + kSmpStartPc)},
            {"SMP_START_SP", i(kSmpBase + kSmpStartSp)},
            {"SMP_START", i(kSmpBase + kSmpStart)},
            {"SMP_WAKE", i(kSmpBase + kSmpWake)},
            {"MAX_CORES", kMaxCores},
            {"IRQ_TIMER", 0},
            {"IRQ_VSYNC", 1},
            {"IRQ_INPUT", 2},
            {"CR_IVT", CR_IVT},
            {"CR_STATUS", CR_STATUS},
            {"CR_CAUSE", CR_CAUSE},
            {"CR_FAULT_ADDR", CR_FAULT_ADDR},
            {"CR_EPC", CR_EPC},
            {"CR_CORE_ID", CR_CORE_ID},
            {"VEC_INVALID_OPCODE", VEC_INVALID_OPCODE},
            {"VEC_MEMORY_FAULT", VEC_MEMORY_FAULT},
            {"VEC_DIVIDE_BY_ZERO", VEC_DIVIDE_BY_ZERO},
            {"VEC_MISALIGNED_PC", VEC_MISALIGNED_PC},
            {"VEC_IRQ_BASE", VEC_IRQ_BASE},
            {"SYS_EXIT", SYS_EXIT},
            {"SYS_PUTCHAR", SYS_PUTCHAR},
            {"SYS_PUTS", SYS_PUTS},
            {"SYS_PRINT_INT", SYS_PRINT_INT},
            {"SYS_PRINT_HEX", SYS_PRINT_HEX},
            {"SYS_GET_CYCLES", SYS_GET_CYCLES},
            {"SYS_GET_TIME_US", SYS_GET_TIME_US},
            {"SYS_RANDOM", SYS_RANDOM},
        };
        const char* buttons[] = {"BTN_SOUTH", "BTN_EAST", "BTN_WEST", "BTN_NORTH", "BTN_L1", "BTN_R1",
                                 "BTN_L2", "BTN_R2", "BTN_BACK", "BTN_START", "BTN_L3", "BTN_R3",
                                 "BTN_GUIDE", "BTN_TOUCHPAD", "BTN_UP", "BTN_DOWN", "BTN_LEFT", "BTN_RIGHT"};
        static_assert(std::size(buttons) == BTN_COUNT);
        for (int b = 0; b < static_cast<int>(BTN_COUNT); ++b) m[buttons[b]] = int64_t{1} << b;
        return m;
    }();
    return symbols;
}

}  // namespace ps5v::emu::pvx
