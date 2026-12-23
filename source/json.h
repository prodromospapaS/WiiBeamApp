#pragma once
#include "error.h"
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

// A small JSON reader, enough for Archive.org metadata and login replies. It builds a value tree; a few hundred
// kilobytes at a time, which the console handles easily. Numbers that come as strings (Archive.org sends sizes that
// way) are read with asInt() too.
namespace json {

struct Value {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool boolean = false;
    double number = 0;
    std::string str;
    std::vector<Value> array;
    std::vector<std::pair<std::string, Value>> object;

    const Value *find(const std::string &key) const {
        for (const auto &kv : object)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
    bool isObject() const { return type == Object; }
    bool isArray() const { return type == Array; }
    std::string asString() const { return type == String ? str : std::string(); }
    bool asBool() const { return type == Bool ? boolean : (type == Number && number != 0); }
    int64_t asInt() const {
        if (type == Number) return (int64_t) number;
        if (type == String) return (int64_t) strtoll(str.c_str(), nullptr, 10);
        return 0;
    }
};

namespace detail {

inline void appendUtf8(std::string &out, unsigned cp) {
    if (cp < 0x80) {
        out += (char) cp;
    } else if (cp < 0x800) {
        out += (char) (0xC0 | (cp >> 6));
        out += (char) (0x80 | (cp & 0x3F));
    } else {
        out += (char) (0xE0 | (cp >> 12));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    }
}

struct Parser {
    const char *p, *end;
    explicit Parser(const std::string &s) : p(s.data()), end(s.data() + s.size()) {}

    [[noreturn]] void fail() { throw Error("The reply from the server could not be read."); }

    void skip() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    }

    unsigned hex4() {
        unsigned v = 0;
        for (int i = 0; i < 4; i++) {
            if (p >= end) fail();
            char c = *p++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else fail();
        }
        return v;
    }

    std::string string() {
        if (p >= end || *p != '"') fail();
        p++;
        std::string out;
        while (p < end) {
            char c = *p++;
            if (c == '"') return out;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (p >= end) fail();
            char e = *p++;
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
                unsigned cp = hex4();
                if (cp >= 0xD800 && cp <= 0xDBFF && p + 1 < end && p[0] == '\\' && p[1] == 'u') {
                    p += 2;
                    unsigned lo = hex4();
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    out += (char) (0xF0 | (cp >> 18));
                    out += (char) (0x80 | ((cp >> 12) & 0x3F));
                    out += (char) (0x80 | ((cp >> 6) & 0x3F));
                    out += (char) (0x80 | (cp & 0x3F));
                } else {
                    appendUtf8(out, cp);
                }
                break;
            }
            default: fail();
            }
        }
        fail();
    }

    Value value() {
        skip();
        if (p >= end) fail();
        char c = *p;
        if (c == '{') return object();
        if (c == '[') return array();
        if (c == '"') {
            Value v;
            v.type = Value::String;
            v.str = string();
            return v;
        }
        if (c == 't' || c == 'f') return boolean();
        if (c == 'n') {
            expect("null");
            return Value{};
        }
        return number();
    }

    void expect(const char *word) {
        for (const char *w = word; *w; w++)
            if (p >= end || *p++ != *w) fail();
    }

    Value boolean() {
        Value v;
        v.type = Value::Bool;
        if (*p == 't') {
            expect("true");
            v.boolean = true;
        } else {
            expect("false");
            v.boolean = false;
        }
        return v;
    }

    Value number() {
        const char *start = p;
        while (p < end && (*p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E' || (*p >= '0' && *p <= '9'))) p++;
        if (p == start) fail();
        Value v;
        v.type = Value::Number;
        v.number = strtod(std::string(start, p).c_str(), nullptr);
        return v;
    }

    Value array() {
        Value v;
        v.type = Value::Array;
        p++; // [
        skip();
        if (p < end && *p == ']') {
            p++;
            return v;
        }
        while (true) {
            v.array.push_back(value());
            skip();
            if (p >= end) fail();
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == ']') {
                p++;
                return v;
            }
            fail();
        }
    }

    Value object() {
        Value v;
        v.type = Value::Object;
        p++; // {
        skip();
        if (p < end && *p == '}') {
            p++;
            return v;
        }
        while (true) {
            skip();
            std::string key = string();
            skip();
            if (p >= end || *p++ != ':') fail();
            v.object.emplace_back(std::move(key), value());
            skip();
            if (p >= end) fail();
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == '}') {
                p++;
                return v;
            }
            fail();
        }
    }
};
} // namespace detail

// Parses JSON text. Throws Error if it is malformed.
inline Value parse(const std::string &text) {
    detail::Parser parser(text);
    Value v = parser.value();
    parser.skip();
    return v;
}

} // namespace json
