// json_min.hpp — 仅供 CLI 使用的最小 JSON 解析/写出（无第三方依赖）
#ifndef FREEZE_JSON_MIN_HPP
#define FREEZE_JSON_MIN_HPP

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace jsonmin {

struct Value {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;

    bool isNull() const { return type == NUL; }
    bool isBool() const { return type == BOOL; }
    bool isNum() const { return type == NUM; }
    bool isStr() const { return type == STR; }
    bool isArr() const { return type == ARR; }
    bool isObj() const { return type == OBJ; }
    bool has(const std::string& k) const { return type == OBJ && obj.count(k); }
    const Value& at(const std::string& k) const {
        static Value nullv;
        auto it = obj.find(k);
        return it == obj.end() ? nullv : it->second;
    }
    const Value& operator[](const std::string& k) const { return at(k); }
    double asNum(double def = 0.0) const { return type == NUM ? num : def; }
    bool asBool(bool def = false) const { return type == BOOL ? b : def; }
    const std::string& asStr() const { return str; }
};

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}
    bool parse(Value& out) {
        pos_ = 0;
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return pos_ == s_.size();
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skipWs() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' ||
                s_[pos_] == '\r'))
            ++pos_;
    }
    bool consume(const char* lit) {
        size_t len = std::strlen(lit);
        if (s_.compare(pos_, len, lit) == 0) { pos_ += len; return true; }
        return false;
    }
    bool parseValue(Value& v) {
        skipWs();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];
        if (c == '{') return parseObj(v);
        if (c == '[') return parseArr(v);
        if (c == '"') { v.type = Value::STR; return parseStr(v.str); }
        if (c == 't') { v.type = Value::BOOL; v.b = true; return consume("true"); }
        if (c == 'f') { v.type = Value::BOOL; v.b = false; return consume("false"); }
        if (c == 'n') { v.type = Value::NUL; return consume("null"); }
        return parseNum(v);
    }
    bool parseObj(Value& v) {
        v.type = Value::OBJ;
        ++pos_;  // {
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
        while (true) {
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != '"') return false;
            std::string key;
            if (!parseStr(key)) return false;
            skipWs();
            if (!consume(":")) return false;
            Value val;
            if (!parseValue(val)) return false;
            v.obj[key] = std::move(val);
            skipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == '}') { ++pos_; return true; }
            return false;
        }
    }
    bool parseArr(Value& v) {
        v.type = Value::ARR;
        ++pos_;  // [
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
        while (true) {
            Value val;
            if (!parseValue(val)) return false;
            v.arr.push_back(std::move(val));
            skipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == ']') { ++pos_; return true; }
            return false;
        }
    }
    bool parseStr(std::string& out) {
        ++pos_;  // opening quote
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char e = s_[pos_++];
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
                        if (pos_ + 4 > s_.size()) return false;
                        unsigned code = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = s_[pos_++];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= h - '0';
                            else if (h >= 'a' && h <= 'f') code |= h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') code |= h - 'A' + 10;
                            else return false;
                        }
                        if (code < 0x80) out.push_back(static_cast<char>(code));
                        else {
                            // 简化：UTF-8 编码 BMP
                            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        }
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool parseNum(Value& v) {
        size_t start = pos_;
        if (s_[pos_] == '-' || s_[pos_] == '+') ++pos_;
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' ||
                c == '+' || c == '-')
                ++pos_;
            else
                break;
        }
        std::string tok = s_.substr(start, pos_ - start);
        try {
            v.num = std::stod(tok);
        } catch (...) {
            return false;
        }
        v.type = Value::NUM;
        return true;
    }
};

inline std::string escapeJson(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                } else o.push_back(c);
        }
    }
    return o;
}

inline std::string num(double x) {
    if (!std::isfinite(x)) return "null";
    std::ostringstream os;
    os.precision(12);
    os << x;
    return os.str();
}

inline std::string dump(const Value& v, int indent = 0) {
    std::string pad(indent * 2, ' ');
    std::string pad1((indent + 1) * 2, ' ');
    switch (v.type) {
        case Value::NUL: return "null";
        case Value::BOOL: return v.b ? "true" : "false";
        case Value::NUM: return num(v.num);
        case Value::STR: return "\"" + escapeJson(v.str) + "\"";
        case Value::ARR: {
            if (v.arr.empty()) return "[]";
            std::string o = "[";
            for (size_t i = 0; i < v.arr.size(); ++i) {
                if (i) o += ",";
                o += "\n" + pad1 + dump(v.arr[i], indent + 1);
            }
            o += "\n" + pad + "]";
            return o;
        }
        case Value::OBJ: {
            if (v.obj.empty()) return "{}";
            std::string o = "{";
            bool first = true;
            for (const auto& kv : v.obj) {
                if (!first) o += ",";
                first = false;
                o += "\n" + pad1 + "\"" + escapeJson(kv.first) + "\": " +
                     dump(kv.second, indent + 1);
            }
            o += "\n" + pad + "}";
            return o;
        }
    }
    return "null";
}

// 便捷构造
inline Value JNum(double x) { Value v; v.type = Value::NUM; v.num = x; return v; }
inline Value JBool(bool x) { Value v; v.type = Value::BOOL; v.b = x; return v; }
inline Value JStr(const std::string& x) { Value v; v.type = Value::STR; v.str = x; return v; }
inline Value JArr() { Value v; v.type = Value::ARR; return v; }
inline Value JObj() { Value v; v.type = Value::OBJ; return v; }

}  // namespace jsonmin

#endif
