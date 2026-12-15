#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace nexrev {

Json Json::array() {
    Json j;
    j.type_ = Type::Array;
    return j;
}

Json Json::object() {
    Json j;
    j.type_ = Type::Object;
    return j;
}

bool Json::as_bool() const {
    if (type_ != Type::Bool) throw JsonError("JSON value is not a boolean");
    return bool_;
}

double Json::as_number() const {
    if (type_ != Type::Number) throw JsonError("JSON value is not a number");
    return num_;
}

const std::string& Json::as_string() const {
    if (type_ != Type::String) throw JsonError("JSON value is not a string");
    return str_;
}

std::size_t Json::size() const {
    if (type_ != Type::Array && type_ != Type::Object) throw JsonError("JSON value is not a container");
    return items_.size();
}

const Json& Json::at(std::size_t i) const {
    if (type_ != Type::Array && type_ != Type::Object) throw JsonError("JSON value is not a container");
    return items_.at(i);
}

void Json::push_back(Json value) {
    if (type_ == Type::Null) type_ = Type::Array;
    if (type_ != Type::Array) throw JsonError("JSON value is not an array");
    items_.push_back(std::move(value));
}

const std::vector<std::string>& Json::keys() const {
    if (type_ != Type::Object) throw JsonError("JSON value is not an object");
    return keys_;
}

const Json* Json::find(const std::string& key) const {
    if (type_ != Type::Object) return nullptr;
    for (std::size_t i = 0; i < keys_.size(); ++i) {
        if (keys_[i] == key) return &items_[i];
    }
    return nullptr;
}

Json& Json::operator[](const std::string& key) {
    if (type_ == Type::Null) type_ = Type::Object;
    if (type_ != Type::Object) throw JsonError("JSON value is not an object");
    for (std::size_t i = 0; i < keys_.size(); ++i) {
        if (keys_[i] == key) return items_[i];
    }
    keys_.push_back(key);
    items_.emplace_back();
    return items_.back();
}

// ---------------------------------------------------------------- serializing

namespace {

void escape_to(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

void newline_to(std::string& out, int indent, int depth) {
    if (indent < 0) return;
    out += '\n';
    out.append(static_cast<std::size_t>(indent * depth), ' ');
}

}  // namespace

void Json::dump_to(std::string& out, int indent, int depth) const {
    switch (type_) {
        case Type::Null: out += "null"; return;
        case Type::Bool: out += bool_ ? "true" : "false"; return;
        case Type::Number: {
            char buf[32];
            if (!std::isfinite(num_)) {
                out += "null";
            } else if (std::floor(num_) == num_ && std::fabs(num_) < 1e15) {
                std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(num_));
                out += buf;
            } else {
                std::snprintf(buf, sizeof buf, "%.17g", num_);
                out += buf;
            }
            return;
        }
        case Type::String: escape_to(out, str_); return;
        case Type::Array:
        case Type::Object: {
            const bool is_obj = type_ == Type::Object;
            if (items_.empty()) {
                out += is_obj ? "{}" : "[]";
                return;
            }
            out += is_obj ? '{' : '[';
            for (std::size_t i = 0; i < items_.size(); ++i) {
                if (i > 0) out += indent < 0 ? ", " : ",";
                newline_to(out, indent, depth + 1);
                if (is_obj) {
                    escape_to(out, keys_[i]);
                    out += ": ";
                }
                items_[i].dump_to(out, indent, depth + 1);
            }
            newline_to(out, indent, depth);
            out += is_obj ? '}' : ']';
            return;
        }
    }
}

std::string Json::dump(int indent) const {
    std::string out;
    dump_to(out, indent, 0);
    return out;
}

// -------------------------------------------------------------------- parsing

namespace {

class Parser {
public:
    explicit Parser(const std::string& text) : t_(text) {}

    Json parse_document() {
        skip_ws();
        Json value = parse_value(0);
        skip_ws();
        if (pos_ != t_.size()) fail("unexpected data after the JSON value");
        return value;
    }

private:
    [[noreturn]] void fail(const std::string& what) const {
        std::size_t line = 1, col = 1;
        for (std::size_t i = 0; i < pos_ && i < t_.size(); ++i) {
            if (t_[i] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        throw JsonError(what + " (line " + std::to_string(line) + ", column " + std::to_string(col) + ")");
    }

    char peek() const { return pos_ < t_.size() ? t_[pos_] : '\0'; }

    void skip_ws() {
        while (pos_ < t_.size() &&
               (t_[pos_] == ' ' || t_[pos_] == '\t' || t_[pos_] == '\n' || t_[pos_] == '\r')) {
            ++pos_;
        }
    }

    Json parse_value(int depth) {
        if (depth > 256) fail("JSON nested too deeply");
        if (pos_ >= t_.size()) fail("unexpected end of JSON");
        const char c = t_[pos_];
        switch (c) {
            case '{': return parse_object(depth);
            case '[': return parse_array(depth);
            case '"': return Json(parse_string());
            case 't': expect_literal("true"); return Json(true);
            case 'f': expect_literal("false"); return Json(false);
            case 'n': expect_literal("null"); return Json();
            default:
                if (c == '-' || (c >= '0' && c <= '9')) return parse_number();
                fail(std::string("unexpected character '") + c + "'");
        }
    }

    void expect_literal(const char* literal) {
        const std::size_t n = std::strlen(literal);
        if (t_.compare(pos_, n, literal) != 0) fail("invalid literal");
        pos_ += n;
    }

    Json parse_object(int depth) {
        ++pos_;  // '{'
        Json obj = Json::object();
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return obj;
        }
        for (;;) {
            skip_ws();
            if (peek() != '"') fail("expected a string key");
            std::string key = parse_string();
            skip_ws();
            if (peek() != ':') fail("expected ':'");
            ++pos_;
            skip_ws();
            obj[key] = parse_value(depth + 1);
            skip_ws();
            const char c = peek();
            ++pos_;
            if (c == ',') continue;
            if (c == '}') return obj;
            --pos_;
            fail("expected ',' or '}'");
        }
    }

    Json parse_array(int depth) {
        ++pos_;  // '['
        Json arr = Json::array();
        skip_ws();
        if (peek() == ']') {
            ++pos_;
            return arr;
        }
        for (;;) {
            skip_ws();
            arr.push_back(parse_value(depth + 1));
            skip_ws();
            const char c = peek();
            ++pos_;
            if (c == ',') continue;
            if (c == ']') return arr;
            --pos_;
            fail("expected ',' or ']'");
        }
    }

    unsigned parse_hex4() {
        if (pos_ + 4 > t_.size()) fail("truncated \\u escape");
        unsigned value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = t_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<unsigned>(c - 'A' + 10);
            else fail("invalid \\u escape");
        }
        return value;
    }

    static void append_utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    std::string parse_string() {
        ++pos_;  // opening quote
        std::string out;
        for (;;) {
            if (pos_ >= t_.size()) fail("unterminated string");
            const char c = t_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= t_.size()) fail("unterminated string");
            const char e = t_[pos_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp = parse_hex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF && t_.compare(pos_, 2, "\\u") == 0) {
                        const std::size_t save = pos_;
                        pos_ += 2;
                        const unsigned lo = parse_hex4();
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else {
                            pos_ = save;
                        }
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: fail("invalid escape in string");
            }
        }
    }

    Json parse_number() {
        const std::size_t start = pos_;
        auto digits = [&] {
            const std::size_t from = pos_;
            while (pos_ < t_.size() && t_[pos_] >= '0' && t_[pos_] <= '9') ++pos_;
            return pos_ > from;
        };
        if (peek() == '-') ++pos_;
        if (peek() == '0') {
            ++pos_;
        } else if (!digits()) {
            fail("invalid number");
        }
        if (peek() == '.') {
            ++pos_;
            if (!digits()) fail("invalid number");
        }
        if (peek() == 'e' || peek() == 'E') {
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            if (!digits()) fail("invalid number");
        }
        const std::string text = t_.substr(start, pos_ - start);
        return Json(std::strtod(text.c_str(), nullptr));
    }

    const std::string& t_;
    std::size_t pos_ = 0;
};

}  // namespace

Json Json::parse(const std::string& text) {
    return Parser(text).parse_document();
}

}  // namespace nexrev
