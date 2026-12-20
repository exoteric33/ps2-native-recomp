#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace ps2::achievements::json {

inline constexpr std::size_t kMaxJsonSize = 1u << 20;  // 1 MiB
inline constexpr int kMaxJsonDepth = 32;

struct Value {
    enum class Type { Null, Bool, Int, Double, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    std::int64_t i = 0;
    double d = 0.0;
    std::string s;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;

    bool is_null() const { return type == Type::Null; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_int() const { return type == Type::Int; }
    bool is_number() const { return type == Type::Int || type == Type::Double; }
    bool is_string() const { return type == Type::String; }
    bool is_array() const { return type == Type::Array; }
    bool is_object() const { return type == Type::Object; }
    const Value *find(const std::string &key) const {
        if (type != Type::Object) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
};

namespace {

class Parser {
public:
    Parser(std::string_view input, std::string_view filename)
        : in_(input), file_(filename.empty() ? "<memory>" : filename) {}

    bool run(Value &out, std::string &err) {
        if (in_.size() > kMaxJsonSize) {
            err = file_ + ":1: size exceeds 1 MiB";
            return false;
        }
        skip_ws();
        if (!parse_value(out, 0, err)) return false;
        skip_ws();
        if (pos_ != in_.size()) {
            err = diag("unexpected trailing characters");
            return false;
        }
        return true;
    }

private:
    std::string_view in_;
    std::string file_;
    std::size_t pos_ = 0;
    int line_ = 1;

    std::string diag(const std::string &msg) const {
        return file_ + ":" + std::to_string(line_) + ": " + msg;
    }

    char peek() const { return pos_ < in_.size() ? in_[pos_] : '\0'; }
    char get() {
        char c = in_[pos_++];
        if (c == '\n') ++line_;
        return c;
    }

    void skip_ws() {
        while (pos_ < in_.size()) {
            char c = in_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') get();
            else break;
        }
    }

    bool parse_value(Value &out, int depth, std::string &err) {
        if (depth > kMaxJsonDepth) {
            err = diag("nesting depth exceeds " + std::to_string(kMaxJsonDepth));
            return false;
        }
        skip_ws();
        if (pos_ >= in_.size()) {
            err = diag("unexpected end of input");
            return false;
        }
        const char c = peek();
        if (c == '{') return parse_object(out, depth + 1, err);
        if (c == '[') return parse_array(out, depth + 1, err);
        if (c == '"') {
            out.type = Value::Type::String;
            return parse_string(out.s, err);
        }
        if (c == 't') return parse_literal("true", out, Value::Type::Bool, true, err);
        if (c == 'f') return parse_literal("false", out, Value::Type::Bool, false, err);
        if (c == 'n') return parse_literal("null", out, Value::Type::Null, false, err);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out, err);
        err = diag(std::string("unexpected character '") + c + "'");
        return false;
    }

    bool parse_literal(std::string_view lit, Value &out, Value::Type t, bool bval, std::string &err) {
        if (in_.substr(pos_, lit.size()) != lit) {
            err = diag(std::string("expected '") + std::string(lit) + "'");
            return false;
        }
        pos_ += lit.size();
        out.type = t;
        out.b = bval;
        return true;
    }

    bool parse_hex4(std::uint32_t &out, std::string &err) {
        if (pos_ + 4 > in_.size()) {
            err = diag("truncated unicode escape");
            return false;
        }
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = get();
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<std::uint32_t>(c - 'A' + 10);
            else {
                err = diag("invalid hex digit in unicode escape");
                return false;
            }
        }
        return true;
    }

    static void append_utf8(std::string &out, std::uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool parse_string(std::string &out, std::string &err) {
        if (peek() != '"') {
            err = diag("expected '\"'");
            return false;
        }
        get();
        out.clear();
        while (pos_ < in_.size()) {
            char c = get();
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20u) {
                err = diag("unescaped control character in string");
                return false;
            }
            if (c == '\\') {
                if (pos_ >= in_.size()) {
                    err = diag("truncated escape sequence");
                    return false;
                }
                char e = get();
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!parse_hex4(cp, err)) return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 > in_.size() || in_[pos_] != '\\' || in_[pos_ + 1] != 'u') {
                            err = diag("missing low surrogate in unicode escape");
                            return false;
                        }
                        pos_ += 2;
                        std::uint32_t lo = 0;
                        if (!parse_hex4(lo, err)) return false;
                        if (lo < 0xDC00u || lo > 0xDFFFu) {
                            err = diag("invalid low surrogate in unicode escape");
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    err = diag(std::string("invalid escape '\\") + e + "'");
                    return false;
                }
            } else {
                out.push_back(c);
            }
        }
        err = diag("unterminated string");
        return false;
    }

    bool parse_number(Value &out, std::string &err) {
        const std::size_t start = pos_;
        bool is_float = false;
        if (peek() == '-') get();
        if (pos_ >= in_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
            err = diag("invalid number");
            return false;
        }
        if (peek() == '0') {
            get();
        } else {
            while (pos_ < in_.size() && std::isdigit(static_cast<unsigned char>(peek()))) get();
        }
        if (pos_ < in_.size() && peek() == '.') {
            is_float = true;
            get();
            if (pos_ >= in_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
                err = diag("invalid fractional number");
                return false;
            }
            while (pos_ < in_.size() && std::isdigit(static_cast<unsigned char>(peek()))) get();
        }
        if (pos_ < in_.size() && (peek() == 'e' || peek() == 'E')) {
            is_float = true;
            get();
            if (pos_ < in_.size() && (peek() == '+' || peek() == '-')) get();
            if (pos_ >= in_.size() || !std::isdigit(static_cast<unsigned char>(peek()))) {
                err = diag("invalid exponent in number");
                return false;
            }
            while (pos_ < in_.size() && std::isdigit(static_cast<unsigned char>(peek()))) get();
        }
        std::string tok(in_.substr(start, pos_ - start));
        errno = 0;
        if (!is_float) {
            char *endp = nullptr;
            long long v = std::strtoll(tok.c_str(), &endp, 10);
            if (errno == 0 && endp == tok.c_str() + tok.size()) {
                out.type = Value::Type::Int;
                out.i = static_cast<std::int64_t>(v);
                return true;
            }
        }
        char *endp = nullptr;
        double dv = std::strtod(tok.c_str(), &endp);
        if (errno != 0 || endp != tok.c_str() + tok.size() || !std::isfinite(dv)) {
            err = diag("number out of range");
            return false;
        }
        out.type = Value::Type::Double;
        out.d = dv;
        return true;
    }

    bool parse_array(Value &out, int depth, std::string &err) {
        get();  // '['
        out.type = Value::Type::Array;
        out.arr.clear();
        skip_ws();
        if (pos_ < in_.size() && peek() == ']') {
            get();
            return true;
        }
        for (;;) {
            Value elem;
            if (!parse_value(elem, depth, err)) return false;
            out.arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= in_.size()) {
                err = diag("unterminated array");
                return false;
            }
            char c = get();
            if (c == ']') return true;
            if (c != ',') {
                err = diag("expected ',' or ']' in array");
                return false;
            }
        }
    }

    bool parse_object(Value &out, int depth, std::string &err) {
        get();  // '{'
        out.type = Value::Type::Object;
        out.obj.clear();
        skip_ws();
        if (pos_ < in_.size() && peek() == '}') {
            get();
            return true;
        }
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key, err)) return false;
            if (out.obj.find(key) != out.obj.end()) {
                err = diag("duplicate key \"" + key + "\"");
                return false;
            }
            skip_ws();
            if (pos_ >= in_.size() || get() != ':') {
                err = diag("expected ':' after object key");
                return false;
            }
            Value val;
            if (!parse_value(val, depth, err)) return false;
            out.obj.emplace(std::move(key), std::move(val));
            skip_ws();
            if (pos_ >= in_.size()) {
                err = diag("unterminated object");
                return false;
            }
            char c = get();
            if (c == '}') return true;
            if (c != ',') {
                err = diag("expected ',' or '}' in object");
                return false;
            }
        }
    }
};

void write_escaped_string(std::string &out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20u) {
                static const char kHex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(kHex[c >> 4]);
                out.push_back(kHex[c & 0xFu]);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void write_value(std::string &out, const Value &v, int indent) {
    switch (v.type) {
    case Value::Type::Null: out += "null"; break;
    case Value::Type::Bool: out += v.b ? "true" : "false"; break;
    case Value::Type::Int: out += std::to_string(v.i); break;
    case Value::Type::Double: out += std::to_string(v.d); break;
    case Value::Type::String: write_escaped_string(out, v.s); break;
    case Value::Type::Array:
        if (v.arr.empty()) {
            out += "[]";
            break;
        }
        out += "[\n";
        for (std::size_t i = 0; i < v.arr.size(); ++i) {
            out.append(static_cast<std::size_t>(indent + 2), ' ');
            write_value(out, v.arr[i], indent + 2);
            if (i + 1 < v.arr.size()) out.push_back(',');
            out.push_back('\n');
        }
        out.append(static_cast<std::size_t>(indent), ' ');
        out.push_back(']');
        break;
    case Value::Type::Object:
        if (v.obj.empty()) {
            out += "{}";
            break;
        }
        out += "{\n";
        std::size_t idx = 0;
        for (const auto &[k, val] : v.obj) {
            out.append(static_cast<std::size_t>(indent + 2), ' ');
            write_escaped_string(out, k);
            out += ": ";
            write_value(out, val, indent + 2);
            if (++idx < v.obj.size()) out.push_back(',');
            out.push_back('\n');
        }
        out.append(static_cast<std::size_t>(indent), ' ');
        out.push_back('}');
        break;
    }
}

}  // namespace

bool parse(std::string_view input, std::string_view filename, Value &out, std::string &err) {
    Parser p(input, filename);
    return p.run(out, err);
}

std::string stringify(const Value &v) {
    std::string out;
    write_value(out, v, 0);
    out.push_back('\n');
    return out;
}

}  // namespace ps2::achievements::json
