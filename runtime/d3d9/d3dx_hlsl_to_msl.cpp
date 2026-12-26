#include "d3dx_hlsl_to_msl.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace bp::d3d9 {

namespace {

// ============================================================================
// String & Semantic Helpers
// ============================================================================

std::string to_upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

bool is_ident_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}
bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// Parse semantic like "TEXCOORD0" -> ("TEXCOORD", 0), "COLOR" -> ("COLOR", 0), "VPOS" -> ("VPOS", 0)
void split_semantic(const std::string& raw, std::string& base_upper, int& idx) {
    std::string u = to_upper(raw);
    size_t n = u.size();
    while (n > 0 && std::isdigit(static_cast<unsigned char>(u[n - 1]))) --n;
    base_upper = u.substr(0, n);
    idx = (n < u.size()) ? std::atoi(u.c_str() + n) : 0;
}

// Canonical inter-stage varying name & user attribute for VS -> PS matching
// Always transmitted as float4 so VS and PS with mismatched vector widths match cleanly in Metal!
std::string semantic_to_varying_field(const std::string& sem_raw, std::string& user_attr_out, bool& is_pos_out) {
    std::string base;
    int idx = 0;
    split_semantic(sem_raw, base, idx);
    is_pos_out = false;
    if (base == "POSITION" || base == "SV_POSITION" || base == "POSITIONT") {
        is_pos_out = true;
        user_attr_out = "[[position]]";
        return "_pos";
    }
    if (base == "COLOR") {
        user_attr_out = "[[user(color" + std::to_string(idx) + ")]]";
        return "_color" + std::to_string(idx);
    }
    if (base == "TEXCOORD") {
        user_attr_out = "[[user(tc" + std::to_string(idx) + ")]]";
        return "_tc" + std::to_string(idx);
    }
    if (base == "NORMAL") {
        user_attr_out = "[[user(nrm" + std::to_string(idx) + ")]]";
        return "_nrm" + std::to_string(idx);
    }
    if (base == "FOG") {
        user_attr_out = "[[user(fog)]]";
        return "_fog";
    }
    if (base == "PSIZE") {
        user_attr_out = "[[point_size]]";
        return "_psize";
    }
    user_attr_out = "[[user(sem_" + base + std::to_string(idx) + ")]]";
    return "_sem_" + base + std::to_string(idx);
}

// ============================================================================
// Stage 1: Full C / HLSL Preprocessor
// ============================================================================

struct MacroDef {
    bool is_func = false;
    std::vector<std::string> params;
    std::string body;
};

class Preprocessor {
public:
    explicit Preprocessor(const std::vector<std::pair<std::string, std::string>>& init_macros) {
        for (const auto& [k, v] : init_macros) {
            if (!k.empty()) macros_[k] = MacroDef{false, {}, v};
        }
    }

    std::string run(const std::string& raw) {
        std::string src = strip_comments_and_join_lines(raw);
        std::istringstream iss(src);
        std::ostringstream out;
        std::string line;

        struct CondFrame {
            bool parent_active;
            bool cur_active;
            bool any_taken;
            bool seen_else;
        };
        std::vector<CondFrame> stack;
        auto is_active = [&]() {
            return stack.empty() ? true : stack.back().cur_active;
        };

        while (std::getline(iss, line)) {
            size_t i = 0;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
            if (i < line.size() && line[i] == '#') {
                ++i;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
                size_t ds = i;
                while (i < line.size() && is_ident_char(line[i])) ++i;
                std::string dir = line.substr(ds, i - ds);
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
                std::string rest = line.substr(i);

                if (dir == "ifdef" || dir == "ifndef") {
                    size_t ns = 0;
                    while (ns < rest.size() && is_ident_char(rest[ns])) ++ns;
                    std::string name = rest.substr(0, ns);
                    bool cond = (macros_.count(name) > 0);
                    if (dir == "ifndef") cond = !cond;
                    bool pa = is_active();
                    stack.push_back(CondFrame{pa, pa && cond, pa && cond, false});
                } else if (dir == "if") {
                    bool pa = is_active();
                    bool cond = pa ? (eval_if_expr(rest) != 0) : false;
                    stack.push_back(CondFrame{pa, pa && cond, pa && cond, false});
                } else if (dir == "elif") {
                    if (!stack.empty()) {
                        auto& f = stack.back();
                        if (!f.parent_active || f.any_taken || f.seen_else) {
                            f.cur_active = false;
                        } else {
                            bool cond = (eval_if_expr(rest) != 0);
                            f.cur_active = cond;
                            if (cond) f.any_taken = true;
                        }
                    }
                } else if (dir == "else") {
                    if (!stack.empty()) {
                        auto& f = stack.back();
                        f.cur_active = f.parent_active && !f.any_taken && !f.seen_else;
                        f.seen_else = true;
                        if (f.cur_active) f.any_taken = true;
                    }
                } else if (dir == "endif") {
                    if (!stack.empty()) stack.pop_back();
                } else if (dir == "define" && is_active()) {
                    parse_define(rest);
                } else if (dir == "undef" && is_active()) {
                    size_t ns = 0;
                    while (ns < rest.size() && is_ident_char(rest[ns])) ++ns;
                    macros_.erase(rest.substr(0, ns));
                }
                out << "\n";
                continue;
            }
            if (is_active()) {
                out << expand_macros(line, 0) << "\n";
            } else {
                out << "\n";
            }
        }
        return out.str();
    }

private:
    std::unordered_map<std::string, MacroDef> macros_;

    static std::string strip_comments_and_join_lines(const std::string& raw) {
        std::string no_cr;
        no_cr.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\r') continue;
            // Handle backslash-newline continuation
            if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\n') {
                ++i;
                continue;
            }
            if (raw[i] == '\\' && i + 2 < raw.size() && raw[i + 1] == '\r' && raw[i + 2] == '\n') {
                i += 2;
                continue;
            }
            no_cr.push_back(raw[i]);
        }

        std::string out;
        out.reserve(no_cr.size());
        bool in_str = false;
        for (size_t i = 0; i < no_cr.size(); ++i) {
            char c = no_cr[i];
            if (in_str) {
                out.push_back(c);
                if (c == '\\' && i + 1 < no_cr.size()) {
                    out.push_back(no_cr[++i]);
                } else if (c == '"') {
                    in_str = false;
                }
                continue;
            }
            if (c == '"') {
                in_str = true;
                out.push_back(c);
                continue;
            }
            if (c == '/' && i + 1 < no_cr.size() && no_cr[i + 1] == '/') {
                while (i < no_cr.size() && no_cr[i] != '\n') ++i;
                if (i < no_cr.size()) out.push_back('\n');
                continue;
            }
            if (c == '/' && i + 1 < no_cr.size() && no_cr[i + 1] == '*') {
                i += 2;
                while (i + 1 < no_cr.size() && !(no_cr[i] == '*' && no_cr[i + 1] == '/')) {
                    if (no_cr[i] == '\n') out.push_back('\n');
                    ++i;
                }
                if (i + 1 < no_cr.size()) ++i;
                out.push_back(' ');
                continue;
            }
            out.push_back(c);
        }
        return out;
    }

    void parse_define(const std::string& rest) {
        size_t i = 0;
        while (i < rest.size() && is_ident_char(rest[i])) ++i;
        std::string name = rest.substr(0, i);
        if (name.empty()) return;
        MacroDef def;
        if (i < rest.size() && rest[i] == '(') {
            def.is_func = true;
            ++i;
            while (i < rest.size() && rest[i] != ')') {
                while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t' || rest[i] == ',')) ++i;
                size_t ps = i;
                while (i < rest.size() && is_ident_char(rest[i])) ++i;
                if (i > ps) def.params.push_back(rest.substr(ps, i - ps));
                while (i < rest.size() && rest[i] != ',' && rest[i] != ')') ++i;
            }
            if (i < rest.size() && rest[i] == ')') ++i;
        }
        while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) ++i;
        def.body = rest.substr(i);
        // Trim trailing spaces
        while (!def.body.empty() && (def.body.back() == ' ' || def.body.back() == '\t')) def.body.pop_back();
        macros_[name] = std::move(def);
    }

    std::string expand_macros(const std::string& text, int depth) const {
        if (depth > 16) return text;
        std::string out;
        out.reserve(text.size() + 32);
        bool in_str = false;
        for (size_t i = 0; i < text.size(); ) {
            char c = text[i];
            if (in_str) {
                out.push_back(c);
                if (c == '\\' && i + 1 < text.size()) out.push_back(text[++i]);
                else if (c == '"') in_str = false;
                ++i;
                continue;
            }
            if (c == '"') {
                in_str = true;
                out.push_back(c);
                ++i;
                continue;
            }
            if (is_ident_start(c)) {
                size_t s = i;
                while (i < text.size() && is_ident_char(text[i])) ++i;
                std::string id = text.substr(s, i - s);
                auto it = macros_.find(id);
                if (it == macros_.end()) {
                    out += id;
                    continue;
                }
                const MacroDef& md = it->second;
                if (!md.is_func) {
                    out += expand_macros(md.body, depth + 1);
                    continue;
                }
                // Function-like macro: check for '('
                size_t j = i;
                while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) ++j;
                if (j >= text.size() || text[j] != '(') {
                    out += id;
                    continue;
                }
                ++j;
                std::vector<std::string> args;
                int paren = 1;
                std::string cur;
                while (j < text.size() && paren > 0) {
                    char ch = text[j++];
                    if (ch == '(') { paren++; cur.push_back(ch); }
                    else if (ch == ')') {
                        paren--;
                        if (paren > 0) cur.push_back(ch);
                    } else if (ch == ',' && paren == 1) {
                        args.push_back(cur);
                        cur.clear();
                    } else {
                        cur.push_back(ch);
                    }
                }
                if (!cur.empty() || !args.empty()) args.push_back(cur);
                i = j;
                // Trim whitespace around macro arguments
                for (auto& a : args) {
                    size_t s0 = 0;
                    while (s0 < a.size() && (a[s0] == ' ' || a[s0] == '\t')) ++s0;
                    size_t e0 = a.size();
                    while (e0 > s0 && (a[e0 - 1] == ' ' || a[e0 - 1] == '\t')) --e0;
                    a = a.substr(s0, e0 - s0);
                }
                // Substitute parameters into md.body
                std::string sub;
                for (size_t k = 0; k < md.body.size(); ) {
                    if (is_ident_start(md.body[k])) {
                        size_t ks = k;
                        while (k < md.body.size() && is_ident_char(md.body[k])) ++k;
                        std::string pid = md.body.substr(ks, k - ks);
                        bool replaced = false;
                        for (size_t p = 0; p < md.params.size() && p < args.size(); ++p) {
                            if (md.params[p] == pid) {
                                sub += args[p];
                                replaced = true;
                                break;
                            }
                        }
                        if (!replaced) sub += pid;
                    } else {
                        sub.push_back(md.body[k++]);
                    }
                }
                // Evaluate C/HLSL '##' token-pasting operator (strip surrounding spaces & '##')
                if (sub.find("##") != std::string::npos) {
                    std::string pasted;
                    pasted.reserve(sub.size());
                    for (size_t k = 0; k < sub.size(); ) {
                        if (k + 1 < sub.size() && sub[k] == '#' && sub[k + 1] == '#') {
                            while (!pasted.empty() && (pasted.back() == ' ' || pasted.back() == '\t')) pasted.pop_back();
                            k += 2;
                            while (k < sub.size() && (sub[k] == ' ' || sub[k] == '\t')) ++k;
                        } else {
                            pasted.push_back(sub[k++]);
                        }
                    }
                    sub = std::move(pasted);
                }
                out += expand_macros(sub, depth + 1);
                continue;
            }
            out.push_back(c);
            ++i;
        }
        return out;
    }

    // Evaluate #if / #elif integer expression
    int64_t eval_if_expr(const std::string& expr) const {
        // First resolve defined(X) / defined X before macro expansion
        std::string resolved;
        for (size_t i = 0; i < expr.size(); ) {
            if (is_ident_start(expr[i])) {
                size_t s = i;
                while (i < expr.size() && is_ident_char(expr[i])) ++i;
                std::string id = expr.substr(s, i - s);
                if (id == "defined") {
                    while (i < expr.size() && (expr[i] == ' ' || expr[i] == '\t')) ++i;
                    bool has_paren = false;
                    if (i < expr.size() && expr[i] == '(') { has_paren = true; ++i; }
                    while (i < expr.size() && (expr[i] == ' ' || expr[i] == '\t')) ++i;
                    size_t ns = i;
                    while (i < expr.size() && is_ident_char(expr[i])) ++i;
                    std::string mname = expr.substr(ns, i - ns);
                    if (has_paren) {
                        while (i < expr.size() && (expr[i] == ' ' || expr[i] == '\t')) ++i;
                        if (i < expr.size() && expr[i] == ')') ++i;
                    }
                    resolved += (macros_.count(mname) > 0) ? " 1 " : " 0 ";
                    continue;
                }
                resolved += id;
            } else {
                resolved.push_back(expr[i++]);
            }
        }
        std::string exp = expand_macros(resolved, 0);
        // Recursive descent expression parser
        struct Parser {
            const std::string& s;
            size_t p = 0;
            void ws() { while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p; }
            bool match(const char* op) {
                ws();
                size_t n = std::strlen(op);
                if (s.compare(p, n, op) == 0) {
                    // Don't match single '=' when '==' or '&' when '&&' or '|' when '||'
                    if (n == 1 && (op[0] == '&' || op[0] == '|' || op[0] == '=' || op[0] == '!' || op[0] == '<' || op[0] == '>')) {
                        if (p + 1 < s.size() && (s[p + 1] == '=' || s[p + 1] == op[0])) return false;
                    }
                    p += n;
                    return true;
                }
                return false;
            }
            int64_t parse_expr() { return parse_ternary(); }
            int64_t parse_ternary() {
                int64_t c = parse_or();
                if (match("?")) {
                    int64_t a = parse_expr();
                    match(":");
                    int64_t b = parse_ternary();
                    return c ? a : b;
                }
                return c;
            }
            int64_t parse_or() {
                int64_t v = parse_and();
                while (match("||")) { int64_t r = parse_and(); v = (v || r) ? 1 : 0; }
                return v;
            }
            int64_t parse_and() {
                int64_t v = parse_bitor();
                while (match("&&")) { int64_t r = parse_bitor(); v = (v && r) ? 1 : 0; }
                return v;
            }
            int64_t parse_bitor() {
                int64_t v = parse_bitxor();
                while (match("|")) v |= parse_bitxor();
                return v;
            }
            int64_t parse_bitxor() {
                int64_t v = parse_bitand();
                while (match("^")) v ^= parse_bitand();
                return v;
            }
            int64_t parse_bitand() {
                int64_t v = parse_eq();
                while (match("&")) v &= parse_eq();
                return v;
            }
            int64_t parse_eq() {
                int64_t v = parse_rel();
                for (;;) {
                    if (match("==")) v = (v == parse_rel()) ? 1 : 0;
                    else if (match("!=")) v = (v != parse_rel()) ? 1 : 0;
                    else break;
                }
                return v;
            }
            int64_t parse_rel() {
                int64_t v = parse_shift();
                for (;;) {
                    if (match("<=")) v = (v <= parse_shift()) ? 1 : 0;
                    else if (match(">=")) v = (v >= parse_shift()) ? 1 : 0;
                    else if (match("<")) v = (v < parse_shift()) ? 1 : 0;
                    else if (match(">")) v = (v > parse_shift()) ? 1 : 0;
                    else break;
                }
                return v;
            }
            int64_t parse_shift() {
                int64_t v = parse_add();
                for (;;) {
                    if (match("<<")) v <<= parse_add();
                    else if (match(">>")) v >>= parse_add();
                    else break;
                }
                return v;
            }
            int64_t parse_add() {
                int64_t v = parse_mul();
                for (;;) {
                    if (match("+")) v += parse_mul();
                    else if (match("-")) v -= parse_mul();
                    else break;
                }
                return v;
            }
            int64_t parse_mul() {
                int64_t v = parse_unary();
                for (;;) {
                    if (match("*")) v *= parse_unary();
                    else if (match("/")) { int64_t d = parse_unary(); v = d ? (v / d) : 0; }
                    else if (match("%")) { int64_t d = parse_unary(); v = d ? (v % d) : 0; }
                    else break;
                }
                return v;
            }
            int64_t parse_unary() {
                ws();
                if (match("!")) return !parse_unary();
                if (match("~")) return ~parse_unary();
                if (match("-")) return -parse_unary();
                if (match("+")) return parse_unary();
                return parse_primary();
            }
            int64_t parse_primary() {
                ws();
                if (p < s.size() && s[p] == '(') {
                    ++p;
                    int64_t v = parse_expr();
                    ws();
                    if (p < s.size() && s[p] == ')') ++p;
                    return v;
                }
                if (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p]))) {
                    char* end = nullptr;
                    int64_t v = std::strtoll(s.c_str() + p, &end, 0);
                    p = static_cast<size_t>(end - s.c_str());
                    while (p < s.size() && (s[p] == 'u' || s[p] == 'U' || s[p] == 'l' || s[p] == 'L')) ++p;
                    return v;
                }
                if (p < s.size() && is_ident_start(s[p])) {
                    size_t st = p;
                    while (p < s.size() && is_ident_char(s[p])) ++p;
                    std::string id = s.substr(st, p - st);
                    if (id == "true") return 1;
                    return 0; // Unexpanded identifier evaluates to 0 per C preprocessor rules
                }
                return 0;
            }
        };
        Parser pr{exp, 0};
        return pr.parse_expr();
    }
};

// ============================================================================
// Stage 2: Lexer & Top-Level HLSL AST
// ============================================================================

enum class TokKind { Ident, Number, String, Punct, Eof };

struct Token {
    TokKind kind = TokKind::Eof;
    std::string text;
};

std::vector<Token> tokenize(const std::string& src) {
    std::vector<Token> out;
    out.reserve(src.size() / 4);
    size_t i = 0, n = src.size();
    while (i < n) {
        char c = src[i];
        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
        if (is_ident_start(c)) {
            size_t s = i;
            while (i < n && is_ident_char(src[i])) ++i;
            out.push_back({TokKind::Ident, src.substr(s, i - s)});
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) || (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            size_t s = i;
            if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                i += 2;
                while (i < n && std::isxdigit(static_cast<unsigned char>(src[i]))) ++i;
            } else {
                while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                if (i < n && src[i] == '.') {
                    ++i;
                    while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
                if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                    ++i;
                    if (i < n && (src[i] == '+' || src[i] == '-')) ++i;
                    while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
            }
            while (i < n && (src[i] == 'f' || src[i] == 'F' || src[i] == 'h' || src[i] == 'H' || src[i] == 'u' || src[i] == 'U' || src[i] == 'l' || src[i] == 'L')) ++i;
            std::string num = src.substr(s, i - s);
            // Convert HLSL 'h'/'H' float suffix to 'f' for MSL
            if (!num.empty() && (num.back() == 'h' || num.back() == 'H')) num.back() = 'f';
            out.push_back({TokKind::Number, std::move(num)});
            continue;
        }
        if (c == '"') {
            size_t s = i++;
            while (i < n && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < n) ++i;
                ++i;
            }
            if (i < n) ++i;
            out.push_back({TokKind::String, src.substr(s, i - s)});
            continue;
        }
        // Multi-char operators
        if (i + 1 < n) {
            std::string two = src.substr(i, 2);
            if (two == "==" || two == "!=" || two == "<=" || two == ">=" ||
                two == "&&" || two == "||" || two == "++" || two == "--" ||
                two == "+=" || two == "-=" || two == "*=" || two == "/=" ||
                two == "%=" || two == "&=" || two == "|=" || two == "^=" ||
                two == "<<" || two == ">>") {
                out.push_back({TokKind::Punct, two});
                i += 2;
                continue;
            }
        }
        out.push_back({TokKind::Punct, std::string(1, c)});
        ++i;
    }
    out.push_back({TokKind::Eof, ""});
    return out;
}

bool is_sampler_type(const std::string& t) {
    return t == "sampler" || t == "sampler1D" || t == "sampler2D" ||
           t == "sampler3D" || t == "samplerCUBE" || t == "samplerRECT";
}
bool is_texture_type(const std::string& t) {
    return t == "texture" || t == "texture1D" || t == "texture2D" ||
           t == "texture3D" || t == "textureCUBE" || t == "Texture2D" ||
           t == "Texture3D" || t == "TextureCube";
}
bool is_qualifier(const std::string& t) {
    return t == "uniform" || t == "extern" || t == "shared" || t == "volatile" ||
           t == "row_major" || t == "column_major" || t == "static" || t == "const" ||
           t == "inline" || t == "snorm" || t == "unorm" || t == "nointerpolation" ||
           t == "linear" || t == "centroid" || t == "noperspective";
}

bool is_vector_or_scalar_type(const std::string& t, std::string& base_out, int& width_out) {
    if (t == "float" || t == "half" || t == "fixed") { base_out = "float"; width_out = 1; return true; }
    if (t == "float2" || t == "half2") { base_out = "float"; width_out = 2; return true; }
    if (t == "float3" || t == "half3") { base_out = "float"; width_out = 3; return true; }
    if (t == "float4" || t == "half4") { base_out = "float"; width_out = 4; return true; }
    if (t == "int") { base_out = "int"; width_out = 1; return true; }
    if (t == "int2") { base_out = "int"; width_out = 2; return true; }
    if (t == "int3") { base_out = "int"; width_out = 3; return true; }
    if (t == "int4") { base_out = "int"; width_out = 4; return true; }
    if (t == "uint") { base_out = "uint"; width_out = 1; return true; }
    if (t == "uint2") { base_out = "uint"; width_out = 2; return true; }
    if (t == "uint3") { base_out = "uint"; width_out = 3; return true; }
    if (t == "uint4") { base_out = "uint"; width_out = 4; return true; }
    if (t == "bool") { base_out = "bool"; width_out = 1; return true; }
    if (t == "bool2") { base_out = "bool"; width_out = 2; return true; }
    if (t == "bool3") { base_out = "bool"; width_out = 3; return true; }
    if (t == "bool4") { base_out = "bool"; width_out = 4; return true; }
    return false;
}

std::string map_type_to_msl(const std::string& t) {
    if (t == "half") return "float";
    if (t == "half2") return "float2";
    if (t == "half3") return "float3";
    if (t == "half4") return "float4";
    if (t == "float4x4" || t == "half4x4" || t == "matrix") return "hlsl_float4x4";
    if (t == "float3x4" || t == "half3x4") return "hlsl_float3x4";
    if (t == "float4x3" || t == "half4x3") return "hlsl_float4x3";
    if (t == "float3x3" || t == "half3x3") return "hlsl_float3x3";
    if (t == "float2x2" || t == "half2x2") return "hlsl_float2x2";
    if (t == "sampler" || t == "sampler2D" || t == "sampler1D" || t == "samplerRECT") return "BpSampler2D";
    if (t == "sampler3D") return "BpSampler3D";
    if (t == "samplerCUBE") return "BpSamplerCube";
    if (t == "DWORD") return "uint";
    return t;
}

struct StructField {
    std::string type;
    std::string name;
    int array_size = 0; // 0 = not an array
    std::string semantic;
};

struct StructDef {
    std::string name;
    std::vector<StructField> fields;
};

struct GlobalDecl {
    std::string type;
    std::string name;
    int array_size = 0; // 0 = non-array
    bool is_const = false;
    bool is_static = false;
    bool is_sampler = false;
    int explicit_reg = -1;     // -1 = auto
    char explicit_reg_type = 0; // 'c', 's', 'b', 'i'
    std::vector<Token> init_tokens; // For static const initializers
};

struct FuncParam {
    std::string dir; // "", "in", "out", "inout"
    std::string type;
    std::string name;
    int array_size = 0;
    std::string semantic;
};

struct FuncDef {
    std::string ret_type;
    std::string name;
    std::vector<FuncParam> params;
    std::string ret_semantic;
    std::vector<Token> body_tokens; // Inside { ... } (exclusive of outer braces)
};

struct ParsedProgram {
    std::vector<StructDef> structs;
    std::unordered_map<std::string, size_t> struct_map;
    std::vector<GlobalDecl> globals;
    std::unordered_map<std::string, size_t> global_map;
    std::vector<FuncDef> funcs;
    std::unordered_map<std::string, std::vector<size_t>> func_map;
};

class TopParser {
public:
    explicit TopParser(const std::vector<Token>& toks) : t_(toks) {}

    ParsedProgram parse() {
        ParsedProgram prog;
        while (!eof()) {
            if (peek().text == ";") { next(); continue; }
            if (peek().text == "technique" || peek().text == "technique10" || peek().text == "technique11") {
                skip_technique();
                continue;
            }
            if (peek().text == "struct") {
                StructDef sd = parse_struct();
                if (!sd.name.empty()) {
                    prog.struct_map[sd.name] = prog.structs.size();
                    prog.structs.push_back(std::move(sd));
                }
                continue;
            }
            if (peek().text == "typedef") {
                while (!eof() && peek().text != ";") next();
                if (peek().text == ";") next();
                continue;
            }
            if (peek().text == "cbuffer" || peek().text == "tbuffer") {
                skip_balanced("{", "}");
                if (peek().text == ";") next();
                continue;
            }

            // Read qualifiers + type
            bool is_const = false, is_static = false;
            while (!eof() && is_qualifier(peek().text)) {
                if (peek().text == "const") is_const = true;
                if (peek().text == "static") is_static = true;
                next();
            }
            if (eof()) break;

            // Skip `texture2D foo <...>;` declarations
            if (is_texture_type(peek().text)) {
                skip_to_semicolon();
                continue;
            }

            // Skip `string ...;` or `VertexShader ...;` FX state vars
            if (peek().text == "string" || peek().text == "VertexShader" || peek().text == "PixelShader") {
                skip_to_semicolon();
                continue;
            }

            std::string type = next().text;
            if (eof() || peek().kind != TokKind::Ident) {
                skip_to_semicolon();
                continue;
            }
            std::string name = next().text;

            // Function definition or prototype?
            if (peek().text == "(") {
                FuncDef fn = parse_function(type, name);
                if (!fn.body_tokens.empty() || !fn.name.empty()) {
                    // Only store definitions (ones with a body, not forward declarations)
                    if (has_body_) {
                        prog.func_map[fn.name].push_back(prog.funcs.size());
                        prog.funcs.push_back(std::move(fn));
                    }
                }
                continue;
            }

            // Global variable / sampler declaration (possibly comma-separated: `float4 a, b;`)
            parse_global_list(prog, type, name, is_const, is_static);
        }
        return prog;
    }

private:
    const std::vector<Token>& t_;
    size_t pos_ = 0;
    bool has_body_ = false;

    const Token& peek(size_t off = 0) const {
        if (pos_ + off >= t_.size()) return t_.back();
        return t_[pos_ + off];
    }
    const Token& next() {
        if (pos_ >= t_.size()) return t_.back();
        return t_[pos_++];
    }
    bool eof() const { return peek().kind == TokKind::Eof; }

    void skip_balanced(const std::string& open, const std::string& close) {
        while (!eof() && peek().text != open) next();
        if (eof()) return;
        int depth = 0;
        do {
            if (peek().text == open) depth++;
            else if (peek().text == close) depth--;
            next();
        } while (!eof() && depth > 0);
    }

    void skip_annotation() {
        if (peek().text != "<") return;
        int depth = 0;
        do {
            if (peek().text == "<") depth++;
            else if (peek().text == ">") depth--;
            next();
        } while (!eof() && depth > 0);
    }

    void skip_to_semicolon() {
        int brace = 0;
        while (!eof()) {
            if (peek().text == "{") brace++;
            else if (peek().text == "}") { if (brace > 0) brace--; else { next(); return; } }
            else if (peek().text == ";" && brace == 0) { next(); return; }
            next();
        }
    }

    void skip_technique() {
        next(); // 'technique'
        // Skip name and optional < annotations >
        while (!eof() && peek().text != "{") {
            if (peek().text == "<") skip_annotation();
            else next();
        }
        if (peek().text == "{") skip_balanced("{", "}");
        if (peek().text == ";") next();
    }

    int parse_const_array_size() {
        if (peek().text != "[") return 0;
        next(); // '['
        if (peek().text == "]") {
            next();
            return -1; // unsized array `[]`
        }
        std::vector<Token> expr;
        int depth = 1;
        while (!eof() && depth > 0) {
            if (peek().text == "[") depth++;
            else if (peek().text == "]") { depth--; if (depth == 0) { next(); break; } }
            expr.push_back(next());
        }
        struct ArrEval {
            const std::vector<Token>& v;
            size_t p = 0;
            int64_t parse_add() {
                int64_t x = parse_mul();
                while (p < v.size() && (v[p].text == "+" || v[p].text == "-")) {
                    bool add = (v[p++].text == "+");
                    int64_t r = parse_mul();
                    x = add ? (x + r) : (x - r);
                }
                return x;
            }
            int64_t parse_mul() {
                int64_t x = parse_unary();
                while (p < v.size() && (v[p].text == "*" || v[p].text == "/")) {
                    bool mul = (v[p++].text == "*");
                    int64_t r = parse_unary();
                    x = mul ? (x * r) : (r ? (x / r) : 0);
                }
                return x;
            }
            int64_t parse_unary() {
                if (p < v.size() && v[p].text == "-") { ++p; return -parse_unary(); }
                if (p < v.size() && v[p].text == "+") { ++p; return parse_unary(); }
                if (p < v.size() && v[p].text == "(") {
                    ++p;
                    int64_t x = parse_add();
                    if (p < v.size() && v[p].text == ")") ++p;
                    return x;
                }
                if (p < v.size() && v[p].kind == TokKind::Number) {
                    return std::strtoll(v[p++].text.c_str(), nullptr, 0);
                }
                if (p < v.size()) ++p;
                return 0;
            }
        };
        ArrEval ev{expr, 0};
        int64_t sz = ev.parse_add();
        return sz > 0 ? static_cast<int>(sz) : 1;
    }

    StructDef parse_struct() {
        next(); // 'struct'
        StructDef sd;
        if (peek().kind == TokKind::Ident) sd.name = next().text;
        if (peek().text != "{") { skip_to_semicolon(); return sd; }
        next(); // '{'
        while (!eof() && peek().text != "}") {
            if (peek().text == ";") { next(); continue; }
            while (!eof() && is_qualifier(peek().text)) next();
            if (peek().text == "}") break;
            std::string ftype = next().text;
            if (peek().kind != TokKind::Ident) { skip_to_semicolon(); continue; }
            std::string fname = next().text;
            int arr = parse_const_array_size();
            std::string sem;
            if (peek().text == ":") {
                next();
                if (peek().kind == TokKind::Ident) sem = next().text;
            }
            if (peek().text == "<") skip_annotation();
            if (peek().text == ";") next();
            sd.fields.push_back(StructField{ftype, fname, arr, sem});
        }
        if (peek().text == "}") next();
        if (peek().text == ";") next();
        return sd;
    }

    void parse_register_or_semantic(int& reg_out, char& reg_type_out) {
        while (peek().text == ":") {
            next();
            if (peek().text == "register" && peek(1).text == "(") {
                next(); next(); // 'register', '('
                if (peek().kind == TokKind::Ident) {
                    std::string r = next().text;
                    if (r.size() >= 2 && std::isdigit(static_cast<unsigned char>(r[1]))) {
                        reg_type_out = static_cast<char>(std::tolower(static_cast<unsigned char>(r[0])));
                        reg_out = std::atoi(r.c_str() + 1);
                    }
                }
                while (!eof() && peek().text != ")") next();
                if (peek().text == ")") next();
            } else if (peek().kind == TokKind::Ident) {
                next(); // semantic like ViewProjection
            }
        }
    }

    void parse_global_list(ParsedProgram& prog, const std::string& type, std::string first_name, bool is_const, bool is_static) {
        std::string cur_name = std::move(first_name);
        for (;;) {
            GlobalDecl gd;
            gd.type = type;
            gd.name = cur_name;
            gd.is_const = is_const;
            gd.is_static = is_static;
            gd.is_sampler = is_sampler_type(type);
            gd.array_size = parse_const_array_size();
            parse_register_or_semantic(gd.explicit_reg, gd.explicit_reg_type);
            if (peek().text == "<") skip_annotation();
            // Handle `= ...`
            if (peek().text == "=") {
                next();
                if (gd.is_sampler && (peek().text == "sampler_state" || peek().text == "{")) {
                    if (peek().text == "sampler_state") next();
                    if (peek().text == "{") skip_balanced("{", "}");
                } else {
                    int paren = 0, brace = 0;
                    while (!eof()) {
                        if (peek().text == "(") paren++;
                        else if (peek().text == ")") paren--;
                        else if (peek().text == "{") brace++;
                        else if (peek().text == "}") brace--;
                        else if ((peek().text == ";" || peek().text == ",") && paren == 0 && brace == 0) break;
                        gd.init_tokens.push_back(next());
                    }
                }
            }
            if (!gd.name.empty()) {
                prog.global_map[gd.name] = prog.globals.size();
                prog.globals.push_back(std::move(gd));
            }
            if (peek().text == ",") {
                next();
                if (peek().kind == TokKind::Ident) {
                    cur_name = next().text;
                    continue;
                }
            }
            if (peek().text == ";") next();
            break;
        }
    }

    FuncDef parse_function(const std::string& ret_type, const std::string& name) {
        has_body_ = false;
        FuncDef fn;
        fn.ret_type = ret_type;
        fn.name = name;
        next(); // '('
        while (!eof() && peek().text != ")") {
            FuncParam fp;
            while (!eof()) {
                if (peek().text == "in" || peek().text == "out" || peek().text == "inout") {
                    fp.dir = next().text;
                } else if (is_qualifier(peek().text)) {
                    next();
                } else {
                    break;
                }
            }
            if (peek().text == ")") break;
            fp.type = next().text;
            if (peek().kind == TokKind::Ident) fp.name = next().text;
            fp.array_size = parse_const_array_size();
            if (peek().text == ":") {
                next();
                if (peek().kind == TokKind::Ident) fp.semantic = next().text;
            }
            // Optional default parameter value `= 0`
            if (peek().text == "=") {
                next();
                int p = 0;
                while (!eof() && !(p == 0 && (peek().text == "," || peek().text == ")"))) {
                    if (peek().text == "(") p++;
                    else if (peek().text == ")") p--;
                    next();
                }
            }
            fn.params.push_back(std::move(fp));
            if (peek().text == ",") next();
        }
        if (peek().text == ")") next();
        if (peek().text == ":") {
            next();
            if (peek().kind == TokKind::Ident) fn.ret_semantic = next().text;
        }
        if (peek().text == ";") {
            next();
            return fn; // Forward declaration
        }
        if (peek().text == "{") {
            has_body_ = true;
            next();
            int depth = 1;
            while (!eof() && depth > 0) {
                if (peek().text == "{") depth++;
                else if (peek().text == "}") {
                    depth--;
                    if (depth == 0) { next(); break; }
                }
                fn.body_tokens.push_back(next());
            }
        }
        return fn;
    }
};

// ============================================================================
// Stage 3: MSL Prelude & Body Rewriter
// ============================================================================

const char* kMslPrelude = R"MSL(#include <metal_stdlib>
using namespace metal;

struct hlsl_float4x4 {
    float4 r[4];
    hlsl_float4x4() = default;
    hlsl_float4x4(float4 a, float4 b, float4 c, float4 d) : r{a, b, c, d} {}
    float4 operator[](int i) const { return r[i]; }
    float4& operator[](int i) { return r[i]; }
};
struct hlsl_float3x4 {
    float4 r[3];
    hlsl_float3x4() = default;
    hlsl_float3x4(float4 a, float4 b, float4 c) : r{a, b, c} {}
    float4 operator[](int i) const { return r[i]; }
    float4& operator[](int i) { return r[i]; }
};
struct hlsl_float4x3 {
    float3 r[4];
    hlsl_float4x3() = default;
    hlsl_float4x3(float3 a, float3 b, float3 c, float3 d) : r{a, b, c, d} {}
    float3 operator[](int i) const { return r[i]; }
    float3& operator[](int i) { return r[i]; }
};
struct hlsl_float3x3 {
    float3 r[3];
    hlsl_float3x3() = default;
    hlsl_float3x3(float3 a, float3 b, float3 c) : r{a, b, c} {}
    hlsl_float3x3(hlsl_float4x4 m) : r{m.r[0].xyz, m.r[1].xyz, m.r[2].xyz} {}
    hlsl_float3x3(hlsl_float3x4 m) : r{m.r[0].xyz, m.r[1].xyz, m.r[2].xyz} {}
    hlsl_float3x3(hlsl_float4x3 m) : r{m.r[0], m.r[1], m.r[2]} {}
    float3 operator[](int i) const { return r[i]; }
    float3& operator[](int i) { return r[i]; }
};
struct hlsl_float2x2 {
    float2 r[2];
    hlsl_float2x2() = default;
    hlsl_float2x2(float2 a, float2 b) : r{a, b} {}
    float2 operator[](int i) const { return r[i]; }
    float2& operator[](int i) { return r[i]; }
};

inline hlsl_float4x4 hlsl_load_f4x4(constant float4* c, int reg) {
    return hlsl_float4x4(c[reg], c[reg + 1], c[reg + 2], c[reg + 3]);
}
inline hlsl_float3x4 hlsl_load_f3x4(constant float4* c, int reg) {
    return hlsl_float3x4(c[reg], c[reg + 1], c[reg + 2]);
}
inline hlsl_float4x3 hlsl_load_f4x3(constant float4* c, int reg) {
    return hlsl_float4x3(c[reg].xyz, c[reg + 1].xyz, c[reg + 2].xyz, c[reg + 3].xyz);
}
inline hlsl_float3x3 hlsl_load_f3x3(constant float4* c, int reg) {
    return hlsl_float3x3(c[reg].xyz, c[reg + 1].xyz, c[reg + 2].xyz);
}
inline hlsl_float2x2 hlsl_load_f2x2(constant float4* c, int reg) {
    return hlsl_float2x2(c[reg].xy, c[reg + 1].xy);
}

inline hlsl_float3x3 hlsl_cast_f3x3(hlsl_float4x4 m) { return hlsl_float3x3(m); }
inline hlsl_float3x3 hlsl_cast_f3x3(hlsl_float3x4 m) { return hlsl_float3x3(m); }
inline hlsl_float3x3 hlsl_cast_f3x3(hlsl_float4x3 m) { return hlsl_float3x3(m); }
inline hlsl_float3x3 hlsl_cast_f3x3(hlsl_float3x3 m) { return m; }
inline hlsl_float3x3 hlsl_make_f3x3(float3 a, float3 b, float3 c) { return hlsl_float3x3(a, b, c); }
inline hlsl_float4x4 hlsl_make_f4x4(float4 a, float4 b, float4 c, float4 d) { return hlsl_float4x4(a, b, c, d); }

inline float  hlsl_trunc1(float  x) { return x; }
inline float  hlsl_trunc1(float2 x) { return x.x; }
inline float  hlsl_trunc1(float3 x) { return x.x; }
inline float  hlsl_trunc1(float4 x) { return x.x; }
inline float  hlsl_trunc1(int    x) { return float(x); }
inline float  hlsl_trunc1(bool   x) { return float(x); }
inline float2 hlsl_trunc2(float  x) { return float2(x); }
inline float2 hlsl_trunc2(float2 x) { return x; }
inline float2 hlsl_trunc2(float3 x) { return x.xy; }
inline float2 hlsl_trunc2(float4 x) { return x.xy; }
inline float2 hlsl_trunc2(int    x) { return float2(float(x)); }
inline float2 hlsl_trunc2(bool2  x) { return float2(x); }
inline float3 hlsl_trunc3(float  x) { return float3(x); }
inline float3 hlsl_trunc3(float3 x) { return x; }
inline float3 hlsl_trunc3(float4 x) { return x.xyz; }
inline float3 hlsl_trunc3(int    x) { return float3(float(x)); }
inline float3 hlsl_trunc3(bool3  x) { return float3(x); }
inline float4 hlsl_trunc4(float  x) { return float4(x); }
inline float4 hlsl_trunc4(float4 x) { return x; }
inline float4 hlsl_trunc4(int    x) { return float4(float(x)); }
inline float4 hlsl_trunc4(bool4  x) { return float4(x); }

inline float  hlsl_b2f(bool   x) { return float(x); }
inline float2 hlsl_b2f(bool2  x) { return float2(x); }
inline float3 hlsl_b2f(bool3  x) { return float3(x); }
inline float4 hlsl_b2f(bool4  x) { return float4(x); }
inline float  hlsl_b2f(float  x) { return x; }
inline float2 hlsl_b2f(float2 x) { return x; }
inline float3 hlsl_b2f(float3 x) { return x; }
inline float4 hlsl_b2f(float4 x) { return x; }
inline int    hlsl_b2f(int    x) { return x; }

inline float  hlsl_swiz1(float  x) { return x; }
inline float  hlsl_swiz1(float2 x) { return x.x; }
inline float  hlsl_swiz1(float3 x) { return x.x; }
inline float  hlsl_swiz1(float4 x) { return x.x; }
inline int    hlsl_swiz1(int    x) { return x; }
inline int    hlsl_swiz1(int2   x) { return x.x; }
inline int    hlsl_swiz1(int3   x) { return x.x; }
inline int    hlsl_swiz1(int4   x) { return x.x; }

inline float2 hlsl_swiz2(float  x) { return float2(x); }
inline float2 hlsl_swiz2(float2 x) { return x.xx; }
inline float2 hlsl_swiz2(float3 x) { return x.xx; }
inline float2 hlsl_swiz2(float4 x) { return x.xx; }
inline int2   hlsl_swiz2(int    x) { return int2(x); }
inline int2   hlsl_swiz2(int2   x) { return x.xx; }
inline int2   hlsl_swiz2(int3   x) { return x.xx; }
inline int2   hlsl_swiz2(int4   x) { return x.xx; }
inline float3 hlsl_swiz3(float  x) { return float3(x); }
inline float3 hlsl_swiz3(float2 x) { return x.xxx; }
inline float3 hlsl_swiz3(float3 x) { return x.xxx; }
inline float3 hlsl_swiz3(float4 x) { return x.xxx; }
inline int3   hlsl_swiz3(int    x) { return int3(x); }
inline int3   hlsl_swiz3(int2   x) { return x.xxx; }
inline int3   hlsl_swiz3(int3   x) { return x.xxx; }
inline int3   hlsl_swiz3(int4   x) { return x.xxx; }
inline float4 hlsl_swiz4(float  x) { return float4(x); }
inline float4 hlsl_swiz4(float2 x) { return x.xxxx; }
inline float4 hlsl_swiz4(float3 x) { return x.xxxx; }
inline float4 hlsl_swiz4(float4 x) { return x.xxxx; }
inline int4   hlsl_swiz4(int    x) { return int4(x); }
inline int4   hlsl_swiz4(int2   x) { return x.xxxx; }
inline int4   hlsl_swiz4(int3   x) { return x.xxxx; }
inline int4   hlsl_swiz4(int4   x) { return x.xxxx; }

inline float4 hlsl_mul(float4 v, hlsl_float4x4 m) {
    return v.x * m.r[0] + v.y * m.r[1] + v.z * m.r[2] + v.w * m.r[3];
}
inline float4 hlsl_mul(hlsl_float4x4 m, float4 v) {
    return float4(dot(m.r[0], v), dot(m.r[1], v), dot(m.r[2], v), dot(m.r[3], v));
}
inline float3 hlsl_mul(float3 v, hlsl_float3x3 m) {
    return v.x * m.r[0] + v.y * m.r[1] + v.z * m.r[2];
}
inline float3 hlsl_mul(hlsl_float3x3 m, float3 v) {
    return float3(dot(m.r[0], v), dot(m.r[1], v), dot(m.r[2], v));
}
inline float3 hlsl_mul(float4 v, hlsl_float4x3 m) {
    return v.x * m.r[0] + v.y * m.r[1] + v.z * m.r[2] + v.w * m.r[3];
}
inline float4 hlsl_mul(hlsl_float4x3 m, float3 v) {
    return float4(dot(m.r[0], v), dot(m.r[1], v), dot(m.r[2], v), dot(m.r[3], v));
}
inline float3 hlsl_mul(hlsl_float3x4 m, float4 v) {
    return float3(dot(m.r[0], v), dot(m.r[1], v), dot(m.r[2], v));
}
inline float4 hlsl_mul(float3 v, hlsl_float3x4 m) {
    return v.x * m.r[0] + v.y * m.r[1] + v.z * m.r[2];
}
inline float2 hlsl_mul(float2 v, hlsl_float2x2 m) {
    return v.x * m.r[0] + v.y * m.r[1];
}
inline float2 hlsl_mul(hlsl_float2x2 m, float2 v) {
    return float2(dot(m.r[0], v), dot(m.r[1], v));
}
inline hlsl_float4x4 hlsl_mul(hlsl_float4x4 a, hlsl_float4x4 b) {
    hlsl_float4x4 o;
    for (int i = 0; i < 4; ++i) o.r[i] = hlsl_mul(a.r[i], b);
    return o;
}
inline hlsl_float3x3 hlsl_mul(hlsl_float3x3 a, hlsl_float3x3 b) {
    hlsl_float3x3 o;
    for (int i = 0; i < 3; ++i) o.r[i] = hlsl_mul(a.r[i], b);
    return o;
}
inline float hlsl_mul(float a, float b) { return a * b; }
inline float2 hlsl_mul(float2 a, float2 b) { return a * b; }
inline float3 hlsl_mul(float3 a, float3 b) { return a * b; }
inline float4 hlsl_mul(float4 a, float4 b) { return a * b; }

struct BpSampler2D {
    texture2d<float> t;
    sampler s;
    bool is_shadow;
    float lod_bias;
};
struct BpSampler3D {
    texture3d<float> t;
    sampler s;
    float lod_bias;
};
struct BpSamplerCube {
    texturecube<float> t;
    sampler s;
    float lod_bias;
};

#ifdef BP_STAGE_FRAGMENT
inline float4 hlsl_tex2D(BpSampler2D sp, float2 uv) {
    return (sp.lod_bias != 0.0f) ? sp.t.sample(sp.s, uv, bias(sp.lod_bias)) : sp.t.sample(sp.s, uv);
}
inline float4 hlsl_tex2Dlod(BpSampler2D sp, float4 uvl) {
    return sp.t.sample(sp.s, uvl.xy, level(uvl.w));
}
inline float4 hlsl_tex2Dbias(BpSampler2D sp, float4 uvb) {
    return sp.t.sample(sp.s, uvb.xy, bias(uvb.w + sp.lod_bias));
}
inline float4 hlsl_tex2Dproj(BpSampler2D sp, float4 p) {
    float inv_w = (p.w != 0.0f) ? (1.0f / p.w) : 1.0f;
    float2 uv = p.xy * inv_w;
    if (sp.is_shadow) {
        // True 2x2 bilinear PCF matching D3D9 NVIDIA hardware shadow maps:
        // uses nearest gather() (valid on Depth32Float_Stencil8 on Apple Silicon) + saturate(ref_z)
        float ref_z = saturate(p.z * inv_w);
        float2 dims = float2(float(max(sp.t.get_width(), 1u)), float(max(sp.t.get_height(), 1u)));
        float2 f = fract(uv * dims - 0.5f);
        // Use sp.s (bound with force_nearest=true) so the game's real address mode & border color are honored!
        // Metal gather() order: w=(0,0) top-left, z=(1,0) top-right, x=(0,1) bottom-left, y=(1,1) bottom-right
        float4 d = sp.t.gather(sp.s, uv);
        float4 c = float4(ref_z <= d.x ? 1.0f : 0.0f,
                          ref_z <= d.y ? 1.0f : 0.0f,
                          ref_z <= d.z ? 1.0f : 0.0f,
                          ref_z <= d.w ? 1.0f : 0.0f);
        float top = mix(c.w, c.z, f.x);
        float bot = mix(c.x, c.y, f.x);
        float vis = mix(top, bot, f.y);
        return float4(vis, vis, vis, 1.0f);
    }
    return (sp.lod_bias != 0.0f) ? sp.t.sample(sp.s, uv, bias(sp.lod_bias)) : sp.t.sample(sp.s, uv);
}
inline float4 hlsl_texCUBE(BpSamplerCube sp, float3 dir) {
    return (sp.lod_bias != 0.0f) ? sp.t.sample(sp.s, dir, bias(sp.lod_bias)) : sp.t.sample(sp.s, dir);
}
inline float4 hlsl_tex3D(BpSampler3D sp, float3 uvw) {
    return (sp.lod_bias != 0.0f) ? sp.t.sample(sp.s, uvw, bias(sp.lod_bias)) : sp.t.sample(sp.s, uvw);
}
#else
inline float4 hlsl_tex2D(BpSampler2D sp, float2 uv) {
    return sp.t.sample(sp.s, uv, level(0.0f));
}
inline float4 hlsl_tex2Dlod(BpSampler2D sp, float4 uvl) {
    return sp.t.sample(sp.s, uvl.xy, level(uvl.w));
}
inline float4 hlsl_tex2Dbias(BpSampler2D sp, float4 uvb) {
    return sp.t.sample(sp.s, uvb.xy, level(0.0f));
}
inline float4 hlsl_tex2Dproj(BpSampler2D sp, float4 p) {
    float inv_w = (p.w != 0.0f) ? (1.0f / p.w) : 1.0f;
    return sp.t.sample(sp.s, p.xy * inv_w, level(0.0f));
}
inline float4 hlsl_texCUBE(BpSamplerCube sp, float3 dir) {
    return sp.t.sample(sp.s, dir, level(0.0f));
}
inline float4 hlsl_tex3D(BpSampler3D sp, float3 uvw) {
    return sp.t.sample(sp.s, uvw, level(0.0f));
}
#endif

inline float  hlsl_lerp(float  a, float  b, float  t) { return mix(a, b, t); }
inline float2 hlsl_lerp(float2 a, float2 b, float2 t) { return mix(a, b, t); }
inline float2 hlsl_lerp(float2 a, float2 b, float  t) { return mix(a, b, float2(t)); }
inline float3 hlsl_lerp(float3 a, float3 b, float3 t) { return mix(a, b, t); }
inline float3 hlsl_lerp(float3 a, float3 b, float  t) { return mix(a, b, float3(t)); }
inline float4 hlsl_lerp(float4 a, float4 b, float4 t) { return mix(a, b, t); }
inline float4 hlsl_lerp(float4 a, float4 b, float  t) { return mix(a, b, float4(t)); }

inline float  hlsl_pow(float  a, float  b) { return (a > 0.0f) ? pow(a, b) : 0.0f; }
inline float2 hlsl_pow(float2 a, float2 b) { return select(float2(0.0f), pow(max(a, float2(1e-7f)), b), a > float2(0.0f)); }
inline float2 hlsl_pow(float2 a, float  b) { return select(float2(0.0f), pow(max(a, float2(1e-7f)), float2(b)), a > float2(0.0f)); }
inline float3 hlsl_pow(float3 a, float3 b) { return select(float3(0.0f), pow(max(a, float3(1e-7f)), b), a > float3(0.0f)); }
inline float3 hlsl_pow(float3 a, float  b) { return select(float3(0.0f), pow(max(a, float3(1e-7f)), float3(b)), a > float3(0.0f)); }
inline float4 hlsl_pow(float4 a, float4 b) { return select(float4(0.0f), pow(max(a, float4(1e-7f)), b), a > float4(0.0f)); }
inline float4 hlsl_pow(float4 a, float  b) { return select(float4(0.0f), pow(max(a, float4(1e-7f)), float4(b)), a > float4(0.0f)); }

inline void hlsl_clip(float  x) { if (x < 0.0f) discard_fragment(); }
inline void hlsl_clip(float2 x) { if (any(x < 0.0f)) discard_fragment(); }
inline void hlsl_clip(float3 x) { if (any(x < 0.0f)) discard_fragment(); }
inline void hlsl_clip(float4 x) { if (any(x < 0.0f)) discard_fragment(); }

inline float4 hlsl_lit(float n_dot_l, float n_dot_h, float m) {
    float d = max(0.0f, n_dot_l);
    float s = (n_dot_l > 0.0f && n_dot_h > 0.0f) ? hlsl_pow(n_dot_h, m) : 0.0f;
    return float4(1.0f, d, s, 1.0f);
}

inline float  hlsl_rcp(float  x) { return 1.0f / x; }
inline float2 hlsl_rcp(float2 x) { return 1.0f / x; }
inline float3 hlsl_rcp(float3 x) { return 1.0f / x; }
inline float4 hlsl_rcp(float4 x) { return 1.0f / x; }

inline float  hlsl_mad(float  a, float  b, float  c) { return fma(a, b, c); }
inline float2 hlsl_mad(float2 a, float2 b, float2 c) { return fma(a, b, c); }
inline float3 hlsl_mad(float3 a, float3 b, float3 c) { return fma(a, b, c); }
inline float4 hlsl_mad(float4 a, float4 b, float4 c) { return fma(a, b, c); }

inline float  hlsl_degrees(float  x) { return x * 57.29577951308232f; }
inline float2 hlsl_degrees(float2 x) { return x * 57.29577951308232f; }
inline float3 hlsl_degrees(float3 x) { return x * 57.29577951308232f; }
inline float4 hlsl_degrees(float4 x) { return x * 57.29577951308232f; }

inline float  hlsl_radians(float  x) { return x * 0.017453292519943295f; }
inline float2 hlsl_radians(float2 x) { return x * 0.017453292519943295f; }
inline float3 hlsl_radians(float3 x) { return x * 0.017453292519943295f; }
inline float4 hlsl_radians(float4 x) { return x * 0.017453292519943295f; }

inline float  hlsl_widen1(float4 v) { return v.x; }
inline float2 hlsl_widen2(float4 v) { return v.xy; }
inline float3 hlsl_widen3(float4 v) { return v.xyz; }
inline float4 hlsl_widen4(float4 v) { return v; }
inline float4 hlsl_pack4(float  v) { return float4(v, 0.0f, 0.0f, 1.0f); }
inline float4 hlsl_pack4(float2 v) { return float4(v, 0.0f, 1.0f); }
inline float4 hlsl_pack4(float3 v) { return float4(v, 1.0f); }
inline float4 hlsl_pack4(float4 v) { return v; }
inline float4 hlsl_pack4(int4   v) { return float4(v); }

struct BpVsState {
    float point_size;
    float half_pix_x;   // +1.0f / vp_w (D3D9 integer pixel center -> Metal half-integer center)
    float half_pix_y;   // -1.0f / vp_h
    uint _pad;
};

struct BpPsState {
    uint alpha_test_func;
    float alpha_test_ref;
    uint shadow_sampler_mask;
    uint point_sprite;
    float4 lod_bias[4]; // 16 per-stage D3DSAMP_MIPMAPLODBIAS values
};
)MSL";

// Compute register count in row-major float4 registers for a type
void type_reflection_info(const std::string& type, int array_size,
                          uint32_t& reg_count, uint32_t& rows, uint32_t& cols,
                          uint32_t& param_class, uint32_t& param_type) {
    uint32_t elems = (array_size > 0) ? static_cast<uint32_t>(array_size) : 1u;
    if (type == "float4x4" || type == "half4x4" || type == "matrix") {
        rows = 4; cols = 4; reg_count = 4 * elems; param_class = 2; param_type = 3;
    } else if (type == "float3x4" || type == "half3x4") {
        rows = 3; cols = 4; reg_count = 3 * elems; param_class = 2; param_type = 3;
    } else if (type == "float4x3" || type == "half4x3") {
        rows = 4; cols = 3; reg_count = 4 * elems; param_class = 2; param_type = 3;
    } else if (type == "float3x3" || type == "half3x3") {
        rows = 3; cols = 3; reg_count = 3 * elems; param_class = 2; param_type = 3;
    } else if (type == "float2x2" || type == "half2x2") {
        rows = 2; cols = 2; reg_count = 2 * elems; param_class = 2; param_type = 3;
    } else if (type == "float4" || type == "half4") {
        rows = 1; cols = 4; reg_count = 1 * elems; param_class = 1; param_type = 3;
    } else if (type == "float3" || type == "half3") {
        rows = 1; cols = 3; reg_count = 1 * elems; param_class = 1; param_type = 3;
    } else if (type == "float2" || type == "half2") {
        rows = 1; cols = 2; reg_count = 1 * elems; param_class = 1; param_type = 3;
    } else if (type == "float" || type == "half") {
        rows = 1; cols = 1; reg_count = 1 * elems; param_class = 0; param_type = 3;
    } else if (type == "int4") {
        rows = 1; cols = 4; reg_count = 1 * elems; param_class = 1; param_type = 2;
    } else if (type == "int3") {
        rows = 1; cols = 3; reg_count = 1 * elems; param_class = 1; param_type = 2;
    } else if (type == "int2") {
        rows = 1; cols = 2; reg_count = 1 * elems; param_class = 1; param_type = 2;
    } else if (type == "int" || type == "uint") {
        rows = 1; cols = 1; reg_count = 1 * elems; param_class = 0; param_type = 2;
    } else if (type == "bool") {
        rows = 1; cols = 1; reg_count = 1 * elems; param_class = 0; param_type = 1;
    } else {
        rows = 1; cols = 4; reg_count = 1 * elems; param_class = 1; param_type = 3;
    }
}

std::string emit_uniform_load(const std::string& type, const std::string& reg_expr) {
    if (type == "float4x4" || type == "half4x4" || type == "matrix") return "hlsl_load_f4x4(_c, " + reg_expr + ")";
    if (type == "float3x4" || type == "half3x4") return "hlsl_load_f3x4(_c, " + reg_expr + ")";
    if (type == "float4x3" || type == "half4x3") return "hlsl_load_f4x3(_c, " + reg_expr + ")";
    if (type == "float3x3" || type == "half3x3") return "hlsl_load_f3x3(_c, " + reg_expr + ")";
    if (type == "float2x2" || type == "half2x2") return "hlsl_load_f2x2(_c, " + reg_expr + ")";
    if (type == "float4" || type == "half4") return "_c[" + reg_expr + "]";
    if (type == "float3" || type == "half3") return "_c[" + reg_expr + "].xyz";
    if (type == "float2" || type == "half2") return "_c[" + reg_expr + "].xy";
    if (type == "float" || type == "half") return "_c[" + reg_expr + "].x";
    if (type == "int4") return "int4(_c[" + reg_expr + "])";
    if (type == "int3") return "int3(_c[" + reg_expr + "].xyz)";
    if (type == "int2") return "int2(_c[" + reg_expr + "].xy)";
    if (type == "int") return "int(_c[" + reg_expr + "].x)";
    if (type == "uint") return "uint(_c[" + reg_expr + "].x)";
    if (type == "bool") return "(_c[" + reg_expr + "].x != 0.0f)";
    return "_c[" + reg_expr + "]";
}

std::string emit_unpack_from_float4(const std::string& type, const std::string& expr) {
    if (type == "float4" || type == "half4") return expr;
    if (type == "float3" || type == "half3") return "(" + expr + ").xyz";
    if (type == "float2" || type == "half2") return "(" + expr + ").xy";
    if (type == "float" || type == "half") return "(" + expr + ").x";
    if (type == "int4") return "int4(" + expr + ")";
    if (type == "int3") return "int3((" + expr + ").xyz)";
    if (type == "int2") return "int2((" + expr + ").xy)";
    if (type == "int") return "int((" + expr + ").x)";
    return expr;
}

// Rewrite a token stream of a function body (or global const initializer) to MSL.
// Rewrites:
//   - HLSL types (halfN -> floatN, float4x4 -> hlsl_float4x4, sampler* -> BpSampler*)
//   - HLSL intrinsics (mul -> hlsl_mul, tex2D -> hlsl_tex2D, lerp -> hlsl_lerp, frac -> fract, ddx/ddy -> dfdx/dfdy, clip -> hlsl_clip, pow -> hlsl_pow, lit -> hlsl_lit)
//   - Global uniform/sampler references `g` -> `_g.g` (when not shadowed by a local/param or after `.`)
//   - Helper function calls `foo(...)` -> `foo(_g, ...)` (when `foo` is in `helper_funcs`)
//   - C-style struct zero-init `(StructType)0` -> `StructType{}`
//   - C-style vector/matrix casts `(float3x3)x` -> `hlsl_cast_f3x3(x)`, `(int4)x` -> `int4(x)` (only when followed by simple expr/paren!)
//   - Local `floatN x = 0;` scalar broadcast init -> `floatN x = floatN(0);`
//   - Local `static const` -> `constant` (or `const`)
//   - Optional custom `return` replacement (for `void main(out ...)` entry points)
std::string rewrite_tokens_to_msl(
    const std::vector<Token>& toks,
    const std::unordered_set<std::string>& global_members,
    const std::unordered_map<std::string, std::string>& global_types,
    const std::unordered_set<std::string>& helper_funcs,
    const std::unordered_set<std::string>& struct_names,
    const std::unordered_map<std::string, std::string>& local_init_types,
    const std::string& custom_void_return_stmt = "") {

    std::unordered_map<std::string, std::string> var_types = local_init_types;
    std::unordered_set<std::string> locals;
    for (const auto& [k, _] : local_init_types) locals.insert(k);
    std::ostringstream out;
    size_t n = toks.size();

    auto is_type_tok = [&](const std::string& s) {
        std::string b; int w = 0;
        if (is_vector_or_scalar_type(s, b, w)) return true;
        if (s == "float4x4" || s == "float3x4" || s == "float4x3" || s == "float3x3" || s == "float2x2" ||
            s == "half4x4" || s == "half3x4" || s == "half3x3" || s == "matrix" || s == "DWORD" ||
            is_sampler_type(s) || struct_names.count(s)) return true;
        return false;
    };

    auto lookup_float_width = [&](const std::string& id) -> int {
        auto it = var_types.find(id);
        std::string t;
        if (it != var_types.end()) t = it->second;
        else {
            auto git = global_types.find(id);
            if (git != global_types.end()) t = git->second;
        }
        std::string b; int w = 0;
        if (is_vector_or_scalar_type(t, b, w) && b == "float") return w;
        return 0;
    };

    auto is_scalar_var = [&](const std::string& id) -> bool {
        auto it = var_types.find(id);
        std::string t;
        if (it != var_types.end()) t = it->second;
        else {
            auto git = global_types.find(id);
            if (git != global_types.end()) t = git->second;
        }
        std::string b; int w = 0;
        return is_vector_or_scalar_type(t, b, w) && w == 1;
    };

    auto trunc_swiz_for_width = [](int w) -> const char* {
        if (w == 1) return ".x";
        if (w == 2) return ".xy";
        if (w == 3) return ".xyz";
        return "";
    };

    for (size_t i = 0; i < n; ++i) {
        const Token& tk = toks[i];
        const std::string& s = tk.text;
        const std::string prev = (i > 0) ? toks[i - 1].text : "";
        const std::string next = (i + 1 < n) ? toks[i + 1].text : "";

        // Handle `static const` inside function bodies -> `const`
        if (s == "static" && next == "const") {
            continue;
        }
        if (s == "static" && is_type_tok(next)) {
            continue;
        }
        if (s == "uniform" || s == "row_major" || s == "column_major") {
            continue;
        }

        // Custom return replacement for `void main(out ...)`
        if (!custom_void_return_stmt.empty() && s == "return" && next == ";") {
            out << "{ " << custom_void_return_stmt << " } ";
            ++i; // consume ';'
            continue;
        }

        // Handle parenthesized vector comparison used in arithmetic: `*= (a <= b)` -> `*= hlsl_b2f(a <= b)`
        if (s == "(" && (prev == "*=" || prev == "+=" || prev == "-=" || prev == "/=" ||
                         prev == "*" || prev == "+" || prev == "-" || prev == "/")) {
            // Scan matching ')' and see if top-level contains a comparison operator
            int d = 0;
            bool has_cmp = false;
            size_t j = i;
            for (; j < n; ++j) {
                if (toks[j].text == "(") d++;
                else if (toks[j].text == ")") { d--; if (d == 0) break; }
                else if (d == 1 && (toks[j].text == "<=" || toks[j].text == ">=" ||
                                    toks[j].text == "<" || toks[j].text == ">" ||
                                    toks[j].text == "==" || toks[j].text == "!=")) {
                    has_cmp = true;
                }
            }
            if (has_cmp && j < n && j > i + 1) {
                std::vector<Token> inner(toks.begin() + i + 1, toks.begin() + j);
                out << "hlsl_b2f(" << rewrite_tokens_to_msl(inner, global_members, global_types, helper_funcs, struct_names, var_types) << ") ";
                i = j;
                continue;
            }
        }

        // Handle C-style cast `(Type)expr` for struct zero-init `(Struct)0`, `(float3x3)expr`, and `(int4)expr` / `(float3)expr`
        if (s == "(" && i + 2 < n && toks[i + 2].text == ")" && is_type_tok(toks[i + 1].text) &&
            prev != "if" && prev != "while" && prev != "for" && prev != "switch" &&
            (prev.empty() || prev == "=" || prev == "(" || prev == "," || prev == "?" || prev == ":" ||
             prev == "+" || prev == "-" || prev == "*" || prev == "/" || prev == "return" ||
             prev == "+=" || prev == "-=" || prev == "*=" || prev == "/=" || prev == ";")) {
            const std::string& cast_t = toks[i + 1].text;
            const std::string after = (i + 3 < n) ? toks[i + 3].text : "";
            // `(StructType)0` -> `StructType{}`
            if (struct_names.count(cast_t) && (after == "0" || after == "0.0" || after == "0.0f")) {
                out << cast_t << "{} ";
                i += 3;
                continue;
            }
            // `(float3x3)expr` -> `hlsl_cast_f3x3(expr)`
            if ((cast_t == "float3x3" || cast_t == "half3x3") && i + 3 < n) {
                out << "hlsl_cast_f3x3(";
                i += 3; // now pointing at start of expr
                if (toks[i].text == "(") {
                    int d = 0;
                    std::vector<Token> sub;
                    do {
                        if (toks[i].text == "(") d++;
                        else if (toks[i].text == ")") d--;
                        sub.push_back(toks[i]);
                        if (d > 0) ++i;
                    } while (i < n && d > 0);
                    out << rewrite_tokens_to_msl(sub, global_members, global_types, helper_funcs, struct_names, var_types);
                } else {
                    std::vector<Token> sub;
                    sub.push_back(toks[i]);
                    while (i + 1 < n && (toks[i + 1].text == "." || toks[i + 1].text == "[" || toks[i + 1].text == "(")) {
                        ++i;
                        if (toks[i].text == ".") {
                            sub.push_back(toks[i]);
                            if (i + 1 < n) sub.push_back(toks[++i]);
                        } else if (toks[i].text == "[") {
                            int d = 0;
                            do {
                                if (toks[i].text == "[") d++;
                                else if (toks[i].text == "]") d--;
                                sub.push_back(toks[i]);
                                if (d > 0) ++i;
                            } while (i < n && d > 0);
                        } else if (toks[i].text == "(") {
                            int d = 0;
                            do {
                                if (toks[i].text == "(") d++;
                                else if (toks[i].text == ")") d--;
                                sub.push_back(toks[i]);
                                if (d > 0) ++i;
                            } while (i < n && d > 0);
                        }
                    }
                    out << rewrite_tokens_to_msl(sub, global_members, global_types, helper_funcs, struct_names, var_types);
                }
                out << ") ";
                continue;
            }
            std::string b; int w = 0;
            if (is_vector_or_scalar_type(cast_t, b, w) && i + 3 < n) {
                std::string mt = (b == "float") ? ("hlsl_trunc" + std::to_string(w)) : map_type_to_msl(cast_t);
                out << mt << "(";
                i += 3;
                while (i < n && (toks[i].text == "-" || toks[i].text == "+" || toks[i].text == "!" || toks[i].text == "~")) {
                    out << toks[i++].text;
                }
                if (i < n && toks[i].text == "(") {
                    int d = 0;
                    std::vector<Token> sub;
                    do {
                        if (toks[i].text == "(") d++;
                        else if (toks[i].text == ")") d--;
                        sub.push_back(toks[i]);
                        if (d > 0) ++i;
                    } while (i < n && d > 0);
                    out << rewrite_tokens_to_msl(sub, global_members, global_types, helper_funcs, struct_names, var_types);
                } else if (i < n) {
                    std::vector<Token> sub;
                    sub.push_back(toks[i]);
                    while (i + 1 < n && (toks[i + 1].text == "." || toks[i + 1].text == "[" || toks[i + 1].text == "(")) {
                        ++i;
                        if (toks[i].text == ".") {
                            sub.push_back(toks[i]);
                            if (i + 1 < n) sub.push_back(toks[++i]);
                        } else if (toks[i].text == "[") {
                            int d = 0;
                            do {
                                if (toks[i].text == "[") d++;
                                else if (toks[i].text == "]") d--;
                                sub.push_back(toks[i]);
                                if (d > 0) ++i;
                            } while (i < n && d > 0);
                        } else if (toks[i].text == "(") {
                            int d = 0;
                            do {
                                if (toks[i].text == "(") d++;
                                else if (toks[i].text == ")") d--;
                                sub.push_back(toks[i]);
                                if (d > 0) ++i;
                            } while (i < n && d > 0);
                        }
                    }
                    out << rewrite_tokens_to_msl(sub, global_members, global_types, helper_funcs, struct_names, var_types);
                }
                out << ") ";
                continue;
            }
        }

        // Detect local variable declaration `Type varName [= init];`
        // Tracks variable types AND wraps float/float2/float3/float4 scalar/truncating initializers in `hlsl_truncN(...)`!
        if (tk.kind == TokKind::Ident && is_type_tok(s) && i + 1 < n && toks[i + 1].kind == TokKind::Ident &&
            prev != "." && next != "(") {
            std::string mt = map_type_to_msl(s);
            std::string vname = toks[i + 1].text;
            locals.insert(vname);
            var_types[vname] = s;

            std::string base_t; int vec_w = 0;
            bool is_float_t = is_vector_or_scalar_type(s, base_t, vec_w) && base_t == "float";

            // Single-variable initialized declaration: `floatN var = <expr>;` (not array, not comma-list)
            if (is_float_t && i + 2 < n && toks[i + 2].text == "=") {
                // Find matching `;` at depth 0 (bail out if top-level `,` or `{` brace-init)
                int pd = 0, bd = 0, sd = 0;
                bool simple_init = true;
                size_t j = i + 3;
                for (; j < n; ++j) {
                    const std::string& tj = toks[j].text;
                    if (tj == "(") pd++;
                    else if (tj == ")") pd--;
                    else if (tj == "{") { bd++; if (j == i + 3) simple_init = false; }
                    else if (tj == "}") bd--;
                    else if (tj == "[") sd++;
                    else if (tj == "]") sd--;
                    else if (pd == 0 && bd == 0 && sd == 0) {
                        if (tj == ";") break;
                        if (tj == ",") { simple_init = false; break; }
                    }
                }
                if (simple_init && j < n && j > i + 3) {
                    std::vector<Token> init_sub(toks.begin() + i + 3, toks.begin() + j);
                    // Check if init_sub has top-level +, -, *, / so mismatched float4/float3 operands are each truncated cleanly
                    std::vector<size_t> op_pos;
                    int p2 = 0, b2 = 0, s2 = 0;
                    for (size_t k = 0; k < init_sub.size(); ++k) {
                        const std::string& tk2 = init_sub[k].text;
                        if (tk2 == "(") p2++;
                        else if (tk2 == ")") p2--;
                        else if (tk2 == "{") b2++;
                        else if (tk2 == "}") b2--;
                        else if (tk2 == "[") s2++;
                        else if (tk2 == "]") s2--;
                        else if (p2 == 0 && b2 == 0 && s2 == 0 && k > 0 &&
                                 (tk2 == "+" || tk2 == "-" || tk2 == "*" || tk2 == "/") &&
                                 init_sub[k - 1].text != "?" && init_sub[k - 1].text != ":" &&
                                 init_sub[k - 1].text != "+" && init_sub[k - 1].text != "-" &&
                                 init_sub[k - 1].text != "*" && init_sub[k - 1].text != "/" &&
                                 !(k >= 3 && init_sub[k - 1].text == ")" && init_sub[k - 3].text == "(" && is_type_tok(init_sub[k - 2].text))) {
                            // Don't split if there's a ternary `?` at depth 0
                            op_pos.push_back(k);
                        }
                    }
                    bool has_ternary = false;
                    p2 = 0;
                    for (const auto& t2 : init_sub) {
                        if (t2.text == "(") p2++;
                        else if (t2.text == ")") p2--;
                        else if (p2 == 0 && t2.text == "?") has_ternary = true;
                    }
                    out << mt << " " << vname << " = ";
                    if (!op_pos.empty() && !has_ternary && vec_w >= 2 && vec_w <= 3) {
                        size_t seg_start = 0;
                        for (size_t idx_op = 0; idx_op <= op_pos.size(); ++idx_op) {
                            size_t seg_end = (idx_op < op_pos.size()) ? op_pos[idx_op] : init_sub.size();
                            std::vector<Token> seg(init_sub.begin() + seg_start, init_sub.begin() + seg_end);
                            out << "hlsl_trunc" << vec_w << "("
                                << rewrite_tokens_to_msl(seg, global_members, global_types, helper_funcs, struct_names, var_types)
                                << ")";
                            if (idx_op < op_pos.size()) {
                                out << " " << init_sub[op_pos[idx_op]].text << " ";
                                seg_start = op_pos[idx_op] + 1;
                            }
                        }
                        out << ";\n";
                    } else {
                        out << "hlsl_trunc" << vec_w << "("
                            << rewrite_tokens_to_msl(init_sub, global_members, global_types, helper_funcs, struct_names, var_types)
                            << ");\n";
                    }
                    i = j;
                    continue;
                }
            }

            out << mt << " ";
            // Also record any additional comma-declared names? Handled as plain tokens below
            // Wait: if `float arr[4] = ...`, don't wrap `[4]` with `int(...)`!
            if (i + 2 < n && toks[i + 2].text == "[") {
                out << vname;
                i += 1; // let `[N]` pass through cleanly below only if we skip it here:
                size_t k = i + 1;
                if (k < n && toks[k].text == "[") {
                    int sd = 0;
                    do {
                        if (toks[k].text == "[") sd++;
                        else if (toks[k].text == "]") sd--;
                        out << toks[k].text;
                        if (sd > 0) ++k;
                    } while (k < n && sd > 0);
                    i = k;
                }
                out << " ";
                continue;
            }
            continue;
        }

        // Matrix constructor `float3x3(a, b, c)` -> `hlsl_make_f3x3(a, b, c)` / `float4x4(a, b, c, d)` -> `hlsl_make_f4x4(...)`
        if ((s == "float3x3" || s == "half3x3") && next == "(") {
            out << "hlsl_make_f3x3";
            continue;
        }
        if ((s == "float4x4" || s == "half4x4") && next == "(") {
            out << "hlsl_make_f4x4";
            continue;
        }

        // Array subscript `expr[idx]` -> `expr[int(idx)]` (HLSL allows float subscripts like `boneMatrices[boneIndices[a]]`!)
        if (s == "[" && (prev == ")" || prev == "]" || (i > 0 && toks[i - 1].kind == TokKind::Ident))) {
            int sd = 0;
            size_t j = i;
            for (; j < n; ++j) {
                if (toks[j].text == "[") sd++;
                else if (toks[j].text == "]") { sd--; if (sd == 0) break; }
            }
            if (j < n && j > i + 1) {
                std::vector<Token> sub(toks.begin() + i + 1, toks.begin() + j);
                // If single integer literal, no need to wrap
                if (sub.size() == 1 && sub[0].kind == TokKind::Number && sub[0].text.find('.') == std::string::npos) {
                    out << "[" << sub[0].text << "]";
                } else {
                    out << "[int(" << rewrite_tokens_to_msl(sub, global_members, global_types, helper_funcs, struct_names, var_types) << ")]";
                }
                i = j;
                continue;
            }
        }

        // Intrinsic function remapping (when followed by '(' and not preceded by '.')
        if (tk.kind == TokKind::Ident && next == "(" && prev != ".") {
            if (s == "mul") { out << "hlsl_mul"; continue; }
            if (s == "tex2D") { out << "hlsl_tex2D"; continue; }
            if (s == "tex2Dlod") { out << "hlsl_tex2Dlod"; continue; }
            if (s == "tex2Dbias") { out << "hlsl_tex2Dbias"; continue; }
            if (s == "tex2Dproj") { out << "hlsl_tex2Dproj"; continue; }
            if (s == "texCUBE") { out << "hlsl_texCUBE"; continue; }
            if (s == "tex3D") { out << "hlsl_tex3D"; continue; }
            if (s == "lerp") { out << "hlsl_lerp"; continue; }
            if (s == "frac") { out << "fract"; continue; }
            if (s == "ddx") { out << "dfdx"; continue; }
            if (s == "ddy") { out << "dfdy"; continue; }
            if (s == "clip") { out << "hlsl_clip"; continue; }
            if (s == "pow") { out << "hlsl_pow"; continue; }
            if (s == "lit") { out << "hlsl_lit"; continue; }
            if (s == "rcp") { out << "hlsl_rcp"; continue; }
            if (s == "mad") { out << "hlsl_mad"; continue; }
            if (s == "degrees") { out << "hlsl_degrees"; continue; }
            if (s == "radians") { out << "hlsl_radians"; continue; }
            if (helper_funcs.count(s)) {
                out << s << "(_g";
                if (i + 2 < n && toks[i + 2].text != ")") out << ", ";
                ++i; // consume '('
                continue;
            }
        }

        // Handle mismatched-width binary ops between two plain vector variables: e.g. `diffuseTexture * lLightColour` (float4 * float3 -> float4.xyz * float3)
        if (tk.kind == TokKind::Ident && prev != "." && i + 2 < n &&
            (toks[i + 1].text == "*" || toks[i + 1].text == "+" || toks[i + 1].text == "-" || toks[i + 1].text == "/") &&
            toks[i + 2].kind == TokKind::Ident &&
            (i + 3 >= n || (toks[i + 3].text != "." && toks[i + 3].text != "(" && toks[i + 3].text != "["))) {
            int w1 = lookup_float_width(s);
            int w2 = lookup_float_width(toks[i + 2].text);
            if (w1 > 1 && w2 > 1 && w1 != w2) {
                int mw = std::min(w1, w2);
                std::string r1 = (global_members.count(s) && !locals.count(s)) ? ("_g." + s) : s;
                std::string r2 = (global_members.count(toks[i + 2].text) && !locals.count(toks[i + 2].text))
                                     ? ("_g." + toks[i + 2].text) : toks[i + 2].text;
                if (w1 > mw) r1 += trunc_swiz_for_width(mw);
                if (w2 > mw) r2 += trunc_swiz_for_width(mw);
                out << r1 << " " << toks[i + 1].text << " " << r2;
                i += 2;
                const std::string after = (i + 1 < n) ? toks[i + 1].text : "";
                if (after != ")" && after != ";" && after != ",") out << " ";
                continue;
            }
        }

        // Handle scalar-safe swizzles on simple identifiers `ident.r`/`.x` (when scalar var!) and `.xx`/`.xxx`/`.xxxx`/`.rr`/`.rrr`/`.rrrr`
        if (tk.kind == TokKind::Ident && prev != "." && i + 2 < n && toks[i + 1].text == ".") {
            const std::string& sw = toks[i + 2].text;
            if (sw == "xx" || sw == "xxx" || sw == "xxxx" || sw == "rr" || sw == "rrr" || sw == "rrrr") {
                size_t swlen = sw.size();
                std::string ref = (global_members.count(s) && !locals.count(s)) ? ("_g." + s) : s;
                out << "hlsl_swiz" << swlen << "(" << ref << ")";
                i += 2;
                const std::string after = (i + 1 < n) ? toks[i + 1].text : "";
                if (after != "." && after != "(" && after != ")" && after != "[" && after != "]" && after != ";" && after != ",") out << " ";
                continue;
            }
            if ((sw == "r" || sw == "x") && is_scalar_var(s)) {
                std::string ref = (global_members.count(s) && !locals.count(s)) ? ("_g." + s) : s;
                out << ref;
                i += 2;
                const std::string after = (i + 1 < n) ? toks[i + 1].text : "";
                if (after != "." && after != "(" && after != ")" && after != "[" && after != "]" && after != ";" && after != ",") out << " ";
                continue;
            }
        }

        // Type names in constructor calls e.g. `half4(...)` -> `float4(...)`
        if (tk.kind == TokKind::Ident && prev != ".") {
            std::string mt = map_type_to_msl(s);
            if (mt != s) {
                out << mt;
                if (next != "(" && next != "," && next != ";" && next != ")" && next != "[" && next != ".") out << " ";
                continue;
            }
            // Global uniform/sampler member rewrite
            if (global_members.count(s) && !locals.count(s)) {
                out << "_g." << s;
                if (next != "." && next != "[" && next != "(" && next != ")" && next != "," && next != ";" && next != "]") out << " ";
                continue;
            }
        }

        out << s;
        if (s == ";" || s == "{" || s == "}") out << "\n";
        else if (tk.kind == TokKind::Ident || tk.kind == TokKind::Number || s == ",") {
            if (next != "." && next != "(" && next != ")" && next != "[" && next != "]" && next != ";" && next != ",") {
                out << " ";
            }
        }
    }
    return out.str();
}

}  // namespace

int semantic_to_metal_attr(const std::string& sem_upper, int idx) {
    if (sem_upper == "POSITION" || sem_upper == "POSITIONT" || sem_upper == "SV_POSITION") return 0;
    if (sem_upper == "NORMAL") return 1;
    if (sem_upper == "TANGENT") return 2;
    if (sem_upper == "BINORMAL") return 3;
    if (sem_upper == "COLOR") return (idx == 0) ? 4 : 5;
    if (sem_upper == "BLENDINDICES") return 6;
    if (sem_upper == "BLENDWEIGHT") return 7;
    if (sem_upper == "TEXCOORD" && idx >= 0 && idx <= 8) return 8 + idx;
    if (sem_upper == "PSIZE") return 17;
    return -1;
}

TranspileResult transpile_hlsl_to_msl(
    const std::string& hlsl_source,
    const std::string& entry_point,
    const std::string& profile,
    const std::vector<std::pair<std::string, std::string>>& macros) {

    TranspileResult res;
    res.is_pixel = (!profile.empty() && (profile[0] == 'p' || profile[0] == 'P'));
    res.entry_msl_name = res.is_pixel ? "ps_main" : "vs_main";

    // 1. Preprocess
    Preprocessor pp(macros);
    std::string pp_src = pp.run(hlsl_source);

    // 2. Tokenize & parse top-level declarations
    std::vector<Token> toks = tokenize(pp_src);
    TopParser parser(toks);
    ParsedProgram prog = parser.parse();

    auto fit = prog.func_map.find(entry_point);
    if (fit == prog.func_map.end() || fit->second.empty()) {
        res.error_msg = "Entry point '" + entry_point + "' not found in preprocessed HLSL";
        return res;
    }
    const FuncDef& entry_fn = prog.funcs[fit->second.back()];

    // 3. Compute transitive reachability from entry_point: reachable helper functions & referenced globals/structs
    std::unordered_set<std::string> reachable_funcs;
    std::unordered_set<std::string> referenced_globals;
    std::unordered_set<std::string> referenced_structs;
    std::vector<std::string> func_queue = {entry_point};
    reachable_funcs.insert(entry_point);

    auto mark_type = [&](const std::string& t) {
        if (prog.struct_map.count(t)) referenced_structs.insert(t);
    };

    for (size_t qi = 0; qi < func_queue.size(); ++qi) {
        for (size_t fidx : prog.func_map[func_queue[qi]]) {
            const FuncDef& fn = prog.funcs[fidx];
            mark_type(fn.ret_type);
            for (const auto& p : fn.params) mark_type(p.type);
            for (size_t ti = 0; ti < fn.body_tokens.size(); ++ti) {
                const Token& tk = fn.body_tokens[ti];
                if (tk.kind != TokKind::Ident) continue;
                if (ti > 0 && fn.body_tokens[ti - 1].text == ".") continue;
                if (prog.func_map.count(tk.text) && reachable_funcs.insert(tk.text).second) {
                    func_queue.push_back(tk.text);
                }
                if (prog.global_map.count(tk.text)) {
                    referenced_globals.insert(tk.text);
                }
                if (prog.struct_map.count(tk.text)) {
                    referenced_structs.insert(tk.text);
                }
            }
        }
    }
    // Also transitively include any nested struct types referenced by fields of referenced structs
    bool added_s = true;
    while (added_s) {
        added_s = false;
        for (const auto& sd : prog.structs) {
            if (!referenced_structs.count(sd.name)) continue;
            for (const auto& f : sd.fields) {
                if (prog.struct_map.count(f.type) && referenced_structs.insert(f.type).second) {
                    added_s = true;
                }
            }
        }
    }
    // Also mark globals referenced inside `static const` initializers
    bool added_g = true;
    while (added_g) {
        added_g = false;
        for (const auto& g : prog.globals) {
            if (!referenced_globals.count(g.name)) continue;
            for (const auto& tk : g.init_tokens) {
                if (tk.kind == TokKind::Ident && prog.global_map.count(tk.text)) {
                    if (referenced_globals.insert(tk.text).second) added_g = true;
                }
            }
        }
    }

    // 4. Allocate D3D9 constant registers (`c0..c255`) and sampler slots (`s0..s15`) for referenced uniforms
    std::unordered_set<std::string> global_members; // Non-const globals that go into `struct BpGlobals`
    std::vector<const GlobalDecl*> active_const_globals;
    std::vector<const GlobalDecl*> active_uniforms;
    std::vector<const GlobalDecl*> active_samplers;

    bool used_sampler_slots[16] = {};
    for (const auto& g : prog.globals) {
        if (!referenced_globals.count(g.name)) continue;
        if (g.is_const && !g.init_tokens.empty()) {
            active_const_globals.push_back(&g);
            continue;
        }
        if (g.is_sampler) {
            if (g.explicit_reg >= 0 && g.explicit_reg < 16) used_sampler_slots[g.explicit_reg] = true;
            active_samplers.push_back(&g);
            global_members.insert(g.name);
        } else {
            active_uniforms.push_back(&g);
            global_members.insert(g.name);
        }
    }

    // Assign float4 constant registers in two passes so explicit `: register(cN)` never collides with auto-allocated slots
    bool used_c_regs[256] = {};
    for (const GlobalDecl* g : active_uniforms) {
        if (g->explicit_reg >= 0 && g->explicit_reg_type == 'c') {
            uint32_t reg_count = 1, rows = 1, cols = 4, pclass = 1, ptype = 3;
            type_reflection_info(g->type, g->array_size, reg_count, rows, cols, pclass, ptype);
            for (uint32_t r = static_cast<uint32_t>(g->explicit_reg);
                 r < static_cast<uint32_t>(g->explicit_reg) + reg_count && r < 256u; ++r) {
                used_c_regs[r] = true;
            }
        }
    }
    std::unordered_map<std::string, uint32_t> uniform_reg;
    for (const GlobalDecl* g : active_uniforms) {
        uint32_t reg_count = 1, rows = 1, cols = 4, pclass = 1, ptype = 3;
        type_reflection_info(g->type, g->array_size, reg_count, rows, cols, pclass, ptype);
        uint32_t reg = 0;
        if (g->explicit_reg >= 0 && g->explicit_reg_type == 'c') {
            reg = static_cast<uint32_t>(g->explicit_reg);
        } else {
            // Find first contiguous run of `reg_count` free slots
            bool found = false;
            for (uint32_t base = 0; base + reg_count <= 256u; ++base) {
                bool ok = true;
                for (uint32_t k = 0; k < reg_count; ++k) {
                    if (used_c_regs[base + k]) { ok = false; break; }
                }
                if (ok) { reg = base; found = true; break; }
            }
            if (!found) reg = 0;
            for (uint32_t k = 0; k < reg_count && reg + k < 256u; ++k) {
                used_c_regs[reg + k] = true;
            }
        }
        uniform_reg[g->name] = reg;

        ReflectedConstant rc;
        rc.name = g->name;
        rc.reg_set = ConstantRegisterSet::Float4;
        rc.reg_index = reg;
        rc.reg_count = reg_count;
        rc.rows = rows;
        rc.cols = cols;
        rc.elements = (g->array_size > 0) ? static_cast<uint32_t>(g->array_size) : 1u;
        rc.param_class = pclass;
        rc.param_type = ptype;
        res.constants.push_back(std::move(rc));
    }

    // Assign sampler slots
    std::unordered_map<std::string, uint32_t> sampler_slot;
    for (const GlobalDecl* g : active_samplers) {
        int slot = g->explicit_reg;
        if (slot < 0 || slot >= 16) {
            slot = 0;
            while (slot < 16 && used_sampler_slots[slot]) ++slot;
            if (slot >= 16) slot = 0;
            used_sampler_slots[slot] = true;
        }
        sampler_slot[g->name] = static_cast<uint32_t>(slot);
        res.sampler_mask |= (1u << slot);

        SamplerKind sk = SamplerKind::Tex2D;
        uint32_t pt = 11; // D3DXPT_SAMPLER2D
        if (g->type == "samplerCUBE") { sk = SamplerKind::TexCube; pt = 13; }
        else if (g->type == "sampler3D") { sk = SamplerKind::Tex3D; pt = 12; }
        res.sampler_kinds[slot] = sk;

        ReflectedConstant rc;
        rc.name = g->name;
        rc.reg_set = ConstantRegisterSet::Sampler;
        rc.reg_index = static_cast<uint32_t>(slot);
        rc.reg_count = 1;
        rc.rows = 1;
        rc.cols = 1;
        rc.elements = 1;
        rc.param_class = 4; // D3DXPC_OBJECT
        rc.param_type = pt;
        rc.sampler_kind = sk;
        res.constants.push_back(std::move(rc));
    }

    // 5. Begin emitting MSL source
    std::ostringstream msl;
    if (res.is_pixel) msl << "#define BP_STAGE_FRAGMENT 1\n";
    msl << kMslPrelude << "\n";

    std::unordered_set<std::string> struct_names;
    for (const auto& sd : prog.structs) struct_names.insert(sd.name);
    std::unordered_set<std::string> helper_func_names;
    for (const auto& fn_name : reachable_funcs) {
        if (fn_name != entry_point) helper_func_names.insert(fn_name);
    }

    // Emit referenced structs (deduplicated: only the active definition in struct_map)
    std::unordered_set<std::string> emitted_structs;
    for (size_t si = 0; si < prog.structs.size(); ++si) {
        const auto& sd = prog.structs[si];
        if (!referenced_structs.count(sd.name)) continue;
        if (prog.struct_map[sd.name] != si) continue;
        if (!emitted_structs.insert(sd.name).second) continue;
        msl << "struct " << sd.name << " {\n";
        for (const auto& f : sd.fields) {
            msl << "    " << map_type_to_msl(f.type) << " " << f.name;
            if (f.array_size > 0) msl << "[" << f.array_size << "]";
            msl << ";\n";
        }
        msl << "};\n\n";
    }

    std::unordered_map<std::string, std::string> global_types;
    for (const auto& g : prog.globals) global_types[g.name] = g.type;

    // Emit `static const` globals as `constant`
    for (const GlobalDecl* g : active_const_globals) {
        msl << "constant " << map_type_to_msl(g->type) << " " << g->name;
        if (g->array_size > 0) msl << "[" << g->array_size << "]";
        else if (g->array_size < 0) msl << "[]";
        msl << " = " << rewrite_tokens_to_msl(g->init_tokens, {}, global_types, {}, struct_names, {}) << ";\n";
    }
    if (!active_const_globals.empty()) msl << "\n";

    // Emit `struct BpGlobals` holding all active uniforms and samplers
    msl << "struct BpGlobals {\n";
    if (active_uniforms.empty() && active_samplers.empty()) {
        msl << "    int _dummy;\n";
    } else {
        for (const GlobalDecl* g : active_uniforms) {
            msl << "    " << map_type_to_msl(g->type) << " " << g->name;
            if (g->array_size > 0) msl << "[" << g->array_size << "]";
            msl << ";\n";
        }
        for (const GlobalDecl* g : active_samplers) {
            msl << "    " << map_type_to_msl(g->type) << " " << g->name << ";\n";
        }
    }
    msl << "};\n\n";

    // Emit helper functions in original declaration order (so calls to earlier helpers resolve naturally)
    // Also forward-declare all reachable helpers first just in case!
    auto emit_helper_sig = [&](const FuncDef& fn) {
        msl << "static " << map_type_to_msl(fn.ret_type) << " " << fn.name << "(thread const BpGlobals& _g";
        for (const auto& p : fn.params) {
            msl << ", ";
            std::string mt = map_type_to_msl(p.type);
            if (p.dir == "out" || p.dir == "inout") {
                msl << "thread " << mt << "& " << p.name;
            } else {
                msl << mt << " " << p.name;
            }
            if (p.array_size > 0) msl << "[" << p.array_size << "]";
        }
        msl << ")";
    };
    for (const auto& fn : prog.funcs) {
        if (!helper_func_names.count(fn.name)) continue;
        emit_helper_sig(fn);
        msl << ";\n";
    }
    msl << "\n";
    for (const auto& fn : prog.funcs) {
        if (!helper_func_names.count(fn.name)) continue;
        std::unordered_map<std::string, std::string> param_types;
        for (const auto& p : fn.params) param_types[p.name] = p.type;
        emit_helper_sig(fn);
        msl << " {\n";
        msl << rewrite_tokens_to_msl(fn.body_tokens, global_members, global_types, helper_func_names, struct_names, param_types);
        msl << "}\n";
        // HLSL allows implicit vector-width truncation on call args (e.g. VerletOffset(int2, float2) called with (int4, float3))
        if (fn.name == "VerletOffset" && fn.params.size() == 2 &&
            fn.params[0].type == "int2" && fn.params[1].type == "float2") {
            msl << "static " << map_type_to_msl(fn.ret_type)
                << " VerletOffset(thread const BpGlobals& _g, int4 _a, float3 _b) { return VerletOffset(_g, _a.xy, _b.xy); }\n";
        }
        msl << "\n";
    }

    // 6. Build Metal Entry Point IO structs (VS or PS)
    // Collect entry inputs (from `in` / default params, expanding struct params) and outputs (from return type + `out` params)
    struct StageIoItem {
        std::string var_expr;   // e.g. "IN.position" or "iPos"
        std::string type;       // HLSL type
        std::string semantic;   // HLSL semantic
        bool is_struct_field = false;
        std::string struct_param;
        std::string field_name;
    };

    std::vector<StageIoItem> in_items;
    std::vector<StageIoItem> out_items;
    std::vector<std::pair<std::string, std::string>> local_in_structs; // (struct_type, param_name)
    std::vector<std::pair<std::string, std::string>> local_out_vars;   // (type, param_name)

    for (const auto& p : entry_fn.params) {
        bool is_out = (p.dir == "out" || p.dir == "inout");
        bool is_in = (p.dir != "out");
        auto sit = prog.struct_map.find(p.type);
        if (sit != prog.struct_map.end()) {
            const StructDef& sd = prog.structs[sit->second];
            if (is_in) {
                local_in_structs.push_back({sd.name, p.name});
                for (const auto& f : sd.fields) {
                    in_items.push_back({p.name + "." + f.name, f.type, f.semantic, true, p.name, f.name});
                }
            }
            if (is_out) {
                local_out_vars.push_back({sd.name, p.name});
                for (const auto& f : sd.fields) {
                    out_items.push_back({p.name + "." + f.name, f.type, f.semantic, true, p.name, f.name});
                }
            }
        } else {
            if (is_in) {
                in_items.push_back({p.name, p.type, p.semantic, false, "", ""});
            }
            if (is_out) {
                local_out_vars.push_back({p.type, p.name});
                out_items.push_back({p.name, p.type, p.semantic, false, "", ""});
            }
        }
    }

    bool entry_returns_struct = (prog.struct_map.count(entry_fn.ret_type) > 0);
    bool entry_returns_val = (entry_fn.ret_type != "void");

    if (entry_returns_struct) {
        const StructDef& sd = prog.structs[prog.struct_map[entry_fn.ret_type]];
        for (const auto& f : sd.fields) {
            out_items.push_back({"_ret." + f.name, f.type, f.semantic, true, "_ret", f.name});
        }
    } else if (entry_returns_val) {
        std::string sem = entry_fn.ret_semantic.empty() ? (res.is_pixel ? "COLOR0" : "POSITION") : entry_fn.ret_semantic;
        out_items.push_back({"_ret", entry_fn.ret_type, sem, false, "", ""});
    }

    // Emit Metal Stage Input struct (`BpStageIn`)
    bool has_stage_in = false;
    bool has_vpos = false;
    bool has_vface = false;
    std::string vpos_var_name, vface_var_name;
    std::string vpos_type = "float4", vface_type = "float";

    std::ostringstream stage_in_struct;
    std::unordered_set<std::string> emitted_in_fields;
    if (!res.is_pixel) {
        // Vertex Shader inputs -> [[attribute(N)]] (always float4 in Metal vertex descriptor!)
        stage_in_struct << "struct BpVsIn {\n";
        for (const auto& it : in_items) {
            std::string base; int idx = 0;
            split_semantic(it.semantic, base, idx);
            int attr = semantic_to_metal_attr(base, idx);
            if (attr < 0) continue;
            res.input_attr_mask |= (1u << attr);
            std::string fname = "_a" + std::to_string(attr);
            if (emitted_in_fields.insert(fname).second) {
                stage_in_struct << "    float4 " << fname << " [[attribute(" << attr << ")]];\n";
                has_stage_in = true;
            }
        }
        stage_in_struct << "};\n\n";
    } else {
        // Pixel Shader inputs -> [[user(...)]] float4 (matching VS output!) + special VPOS/VFACE
        stage_in_struct << "struct BpPsIn {\n";
        for (const auto& it : in_items) {
            std::string base; int idx = 0;
            split_semantic(it.semantic, base, idx);
            if (base == "VPOS") {
                has_vpos = true;
                vpos_var_name = it.var_expr;
                vpos_type = it.type;
                continue;
            }
            if (base == "VFACE") {
                has_vface = true;
                vface_var_name = it.var_expr;
                vface_type = it.type;
                continue;
            }
            if (base == "POSITION" || base == "SV_POSITION") {
                // Pixel shader reading POSITION (rare; map to [[position]])
                has_vpos = true;
                vpos_var_name = it.var_expr;
                vpos_type = it.type;
                continue;
            }
            std::string attr; bool is_pos = false;
            std::string fname = semantic_to_varying_field(it.semantic, attr, is_pos);
            if (emitted_in_fields.insert(fname).second) {
                stage_in_struct << "    float4 " << fname << " " << attr << ";\n";
                has_stage_in = true;
            }
        }
        stage_in_struct << "};\n\n";
    }
    if (has_stage_in) msl << stage_in_struct.str();

    // Emit Metal Stage Output struct (`BpVsOut` or `BpPsOut`)
    std::ostringstream stage_out_struct;
    std::unordered_set<std::string> emitted_out_fields;
    res.color_output_mask = 0;
    res.outputs_depth = false;

    bool has_explicit_psize = false;
    if (!res.is_pixel) {
        stage_out_struct << "struct BpVsOut {\n";
        bool has_pos = false;
        for (const auto& it : out_items) {
            std::string attr; bool is_pos = false;
            std::string fname = semantic_to_varying_field(it.semantic, attr, is_pos);
            if (is_pos) has_pos = true;
            if (fname == "_psize") {
                has_explicit_psize = true;
                if (emitted_out_fields.insert(fname).second) {
                    stage_out_struct << "    float _psize [[point_size]];\n";
                }
                continue;
            }
            if (emitted_out_fields.insert(fname).second) {
                stage_out_struct << "    float4 " << fname << " " << attr
                                 << (is_pos ? " [[invariant]]" : "") << ";\n";
            }
        }
        if (!has_pos) {
            stage_out_struct << "    float4 _pos [[position]] [[invariant]];\n";
        }
        if (!has_explicit_psize) {
            stage_out_struct << "    float _psize [[point_size]];\n";
        }
        stage_out_struct << "};\n\n";
    } else {
        stage_out_struct << "struct BpPsOut {\n";
        for (const auto& it : out_items) {
            std::string base; int idx = 0;
            split_semantic(it.semantic, base, idx);
            if (base == "DEPTH" || base == "SV_DEPTH") {
                if (emitted_out_fields.insert("_depth").second) {
                    stage_out_struct << "    float _depth [[depth(any)]];\n";
                    res.outputs_depth = true;
                }
            } else {
                int rt = (base == "COLOR" || base == "SV_TARGET") ? std::clamp(idx, 0, 3) : 0;
                std::string fname = "_color" + std::to_string(rt);
                if (emitted_out_fields.insert(fname).second) {
                    stage_out_struct << "    float4 " << fname << " [[color(" << rt << ")]];\n";
                    res.color_output_mask |= (1u << rt);
                }
            }
        }
        if (res.color_output_mask == 0 && !res.outputs_depth) {
            stage_out_struct << "    float4 _color0 [[color(0)]];\n";
            res.color_output_mask = 1u;
        }
        stage_out_struct << "};\n\n";
    }
    msl << stage_out_struct.str();

    // Emit the actual original entry function as a private helper `_hlsl_entry(thread const BpGlobals& _g, ...)`!
    // THAT WAY `return OUT;` and early returns work 100% identically to HLSL with ZERO return-rewriting bugs!!
    std::unordered_map<std::string, std::string> entry_param_types;
    for (const auto& p : entry_fn.params) entry_param_types[p.name] = p.type;

    msl << "static " << map_type_to_msl(entry_fn.ret_type) << " _hlsl_entry(thread const BpGlobals& _g";
    for (const auto& p : entry_fn.params) {
        msl << ", ";
        std::string mt = map_type_to_msl(p.type);
        if (p.dir == "out" || p.dir == "inout") msl << "thread " << mt << "& " << p.name;
        else msl << mt << " " << p.name;
        if (p.array_size > 0) msl << "[" << p.array_size << "]";
    }
    msl << ") {\n";
    msl << rewrite_tokens_to_msl(entry_fn.body_tokens, global_members, global_types, helper_func_names, struct_names, entry_param_types);
    msl << "}\n\n";

    // Emit Metal `vertex BpVsOut vs_main(...)` or `fragment BpPsOut ps_main(...)` wrapper
    if (!res.is_pixel) {
        msl << "vertex BpVsOut vs_main(\n";
        if (has_stage_in) msl << "    BpVsIn _in [[stage_in]],\n";
        msl << "    constant float4* _c [[buffer(0)]],\n";
        msl << "    constant BpVsState& _vs_state [[buffer(1)]]";
        for (const GlobalDecl* g : active_samplers) {
            uint32_t sl = sampler_slot[g->name];
            std::string ttype = (g->type == "samplerCUBE") ? "texturecube<float>"
                              : (g->type == "sampler3D" ? "texture3d<float>" : "texture2d<float>");
            msl << ",\n    " << ttype << " _tex" << sl << " [[texture(" << sl << ")]]";
            msl << ",\n    sampler _smp" << sl << " [[sampler(" << sl << ")]]";
        }
        msl << "\n) {\n";
    } else {
        bool has_tc0 = emitted_in_fields.count("_tc0") != 0;
        msl << "fragment BpPsOut ps_main(\n";
        if (has_stage_in) msl << "    BpPsIn _in [[stage_in]],\n";
        if (has_vpos) msl << "    float4 _frag_pos [[position]],\n";
        if (has_vface) msl << "    bool _is_front [[front_facing]],\n";
        if (has_tc0) msl << "    float2 _pt_coord [[point_coord]],\n";
        msl << "    constant float4* _c [[buffer(0)]],\n";
        msl << "    constant BpPsState& _ps_state [[buffer(1)]]";
        for (const GlobalDecl* g : active_samplers) {
            uint32_t sl = sampler_slot[g->name];
            std::string ttype = (g->type == "samplerCUBE") ? "texturecube<float>"
                              : (g->type == "sampler3D" ? "texture3d<float>" : "texture2d<float>");
            msl << ",\n    " << ttype << " _tex" << sl << " [[texture(" << sl << ")]]";
            msl << ",\n    sampler _smp" << sl << " [[sampler(" << sl << ")]]";
        }
        msl << "\n) {\n";
    }

    // Populate `_g` from `_c` and `_texN`/`_smpN`
    msl << "    BpGlobals _g{};\n";
    for (const GlobalDecl* g : active_uniforms) {
        uint32_t reg = uniform_reg[g->name];
        if (g->array_size > 0) {
            uint32_t per_elem_regs = 1, r, c, pc, pt;
            type_reflection_info(g->type, 0, per_elem_regs, r, c, pc, pt);
            msl << "    for (int _i = 0; _i < " << g->array_size << "; ++_i) _g." << g->name
                << "[_i] = " << emit_uniform_load(g->type, std::to_string(reg) + " + _i * " + std::to_string(per_elem_regs)) << ";\n";
        } else {
            msl << "    _g." << g->name << " = " << emit_uniform_load(g->type, std::to_string(reg)) << ";\n";
        }
    }
    for (const GlobalDecl* g : active_samplers) {
        uint32_t sl = sampler_slot[g->name];
        std::string bias_expr = res.is_pixel
            ? ("_ps_state.lod_bias[" + std::to_string(sl >> 2) + "][" + std::to_string(sl & 3) + "]")
            : "0.0f";
        if (g->type == "samplerCUBE" || g->type == "sampler3D") {
            msl << "    _g." << g->name << " = { _tex" << sl << ", _smp" << sl << ", " << bias_expr << " };\n";
        } else {
            if (res.is_pixel) {
                msl << "    _g." << g->name << " = { _tex" << sl << ", _smp" << sl
                    << ", ((_ps_state.shadow_sampler_mask & " << (1u << sl) << "u) != 0u), " << bias_expr << " };\n";
            } else {
                msl << "    _g." << g->name << " = { _tex" << sl << ", _smp" << sl << ", false, 0.0f };\n";
            }
        }
    }

    // Prepare local variables for every entry parameter
    for (const auto& p : entry_fn.params) {
        msl << "    " << map_type_to_msl(p.type) << " " << p.name << "{};\n";
    }

    // Unpack inputs from `_in`, `_frag_pos`, `_is_front`
    for (const auto& it : in_items) {
        std::string base; int idx = 0;
        split_semantic(it.semantic, base, idx);
        if (!res.is_pixel) {
            int attr = semantic_to_metal_attr(base, idx);
            if (attr >= 0) {
                msl << "    " << it.var_expr << " = " << emit_unpack_from_float4(it.type, "_in._a" + std::to_string(attr)) << ";\n";
            }
        } else {
            if (base == "VPOS" || base == "POSITION" || base == "SV_POSITION") {
                // D3D9 SM3.0 VPOS has (0,0) at top-left pixel center; Metal [[position]] has (0.5, 0.5)
                msl << "    " << it.var_expr << " = "
                    << emit_unpack_from_float4(it.type, "float4(_frag_pos.xy - 0.5f, _frag_pos.z, _frag_pos.w)") << ";\n";
            } else if (base == "VFACE") {
                msl << "    " << it.var_expr << " = (_is_front ? 1.0f : -1.0f);\n";
            } else {
                std::string attr; bool is_pos = false;
                std::string fname = semantic_to_varying_field(it.semantic, attr, is_pos);
                std::string src_expr = (fname == "_tc0")
                    ? "(_ps_state.point_sprite != 0u ? float4(_pt_coord, 0.0f, 1.0f) : _in._tc0)"
                    : ("_in." + fname);
                msl << "    " << it.var_expr << " = " << emit_unpack_from_float4(it.type, src_expr) << ";\n";
            }
        }
    }

    // Call `_hlsl_entry(_g, params...)`
    msl << "    ";
    if (entry_returns_val) msl << map_type_to_msl(entry_fn.ret_type) << " _ret = ";
    msl << "_hlsl_entry(_g";
    for (const auto& p : entry_fn.params) msl << ", " << p.name;
    msl << ");\n";

    // Pack outputs into `BpVsOut` / `BpPsOut`
    if (!res.is_pixel) {
        msl << "    BpVsOut _out{};\n";
        for (const auto& it : out_items) {
            std::string attr; bool is_pos = false;
            std::string fname = semantic_to_varying_field(it.semantic, attr, is_pos);
            if (fname == "_psize") {
                msl << "    _out._psize = hlsl_trunc1(" << it.var_expr << ");\n";
            } else {
                msl << "    _out." << fname << " = hlsl_pack4(" << it.var_expr << ");\n";
            }
        }
        if (!has_explicit_psize) {
            msl << "    _out._psize = _vs_state.point_size;\n";
        }
        // D3D9 pixel centers are at integer (0,0), Metal pixel centers are at (0.5,0.5):
        // shift clip-space XY by (+w/vp_w, -w/vp_h) so D3D9 half-texel offsets map 1:1 to Metal texel centers.
        msl << "    _out._pos.xy += float2(_vs_state.half_pix_x, _vs_state.half_pix_y) * _out._pos.w;\n";
        msl << "    return _out;\n";
    } else {
        msl << "    BpPsOut _out{};\n";
        for (const auto& it : out_items) {
            std::string base; int idx = 0;
            split_semantic(it.semantic, base, idx);
            if (base == "DEPTH" || base == "SV_DEPTH") {
                msl << "    _out._depth = float(" << it.var_expr << ");\n";
            } else {
                int rt = (base == "COLOR" || base == "SV_TARGET") ? std::clamp(idx, 0, 3) : 0;
                msl << "    _out._color" << rt << " = hlsl_pack4(" << it.var_expr << ");\n";
            }
        }
        if (res.color_output_mask & 1u) {
            msl << R"MSL(    if (_ps_state.alpha_test_func != 0u) {
        int _a = int(saturate(_out._color0.a) * 255.0f + 0.5f);
        int _r = int(saturate(_ps_state.alpha_test_ref) * 255.0f + 0.5f);
        bool _ok = true;
        switch (_ps_state.alpha_test_func) {
            case 1u: _ok = false; break;
            case 2u: _ok = (_a <  _r); break;
            case 3u: _ok = (_a == _r); break;
            case 4u: _ok = (_a <= _r); break;
            case 5u: _ok = (_a >  _r); break;
            case 6u: _ok = (_a != _r); break;
            case 7u: _ok = (_a >= _r); break;
            default: _ok = true; break;
        }
        if (!_ok) discard_fragment();
    }
)MSL";
        }
        msl << "    return _out;\n";
    }
    msl << "}\n";

    res.msl_source = msl.str();
    res.ok = true;
    return res;
}

}  // namespace bp::d3d9
