#pragma once
// Minimal JSON value, parser and serializer -- just enough for the config,
// manifest and state files, with no third-party dependency. Objects keep
// insertion order (like Python dicts) so rewritten config files keep their
// layout.

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

namespace nexrev {

struct JsonError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : type_(Type::Bool), bool_(b) {}
    Json(int n) : type_(Type::Number), num_(n) {}
    Json(long long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
    Json(double d) : type_(Type::Number), num_(d) {}
    Json(const char* s) : type_(Type::String), str_(s) {}
    Json(std::string s) : type_(Type::String), str_(std::move(s)) {}

    static Json array();
    static Json object();

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool() const;
    double as_number() const;
    const std::string& as_string() const;

    // Arrays and objects.
    std::size_t size() const;
    // Arrays: element i. Objects: the value of the i-th key.
    const Json& at(std::size_t i) const;
    void push_back(Json value);

    // Objects.
    const std::vector<std::string>& keys() const;
    const Json* find(const std::string& key) const;
    // Inserts null if the key is missing; turns a null value into an object.
    Json& operator[](const std::string& key);

    // indent < 0: one line, Python's default ", " / ": " separators.
    // indent >= 0: pretty-printed like Python's json.dump(indent=N).
    std::string dump(int indent = -1) const;
    static Json parse(const std::string& text);

private:
    void dump_to(std::string& out, int indent, int depth) const;

    Type type_ = Type::Null;
    bool bool_ = false;
    double num_ = 0;
    std::string str_;
    std::vector<Json> items_;        // array elements, or object values
    std::vector<std::string> keys_;  // object keys, parallel to items_
};

}  // namespace nexrev
