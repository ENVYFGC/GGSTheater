#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <memory>

namespace mp {

struct Value {
    enum class Type { Nil, Bool, Int, UInt, Float, Str, Bin, Arr, Map } type = Type::Nil;
    bool b = false;
    int64_t i = 0;
    uint64_t u = 0;
    double f = 0;
    std::string s;
    std::vector<Value> a;

    static Value Nil() { return {}; }
    static Value Int(int64_t v) { Value x; x.type = Type::Int; x.i = v; return x; }
    static Value Str(const std::string& v) { Value x; x.type = Type::Str; x.s = v; return x; }
    static Value Arr(std::vector<Value> v) { Value x; x.type = Type::Arr; x.a = std::move(v); return x; }

    bool IsArr() const { return type == Type::Arr; }
    size_t Size() const { return a.size(); }
    const Value& operator[](size_t k) const
    {
        static const Value nil;
        return k < a.size() ? a[k] : nil;
    }
    int64_t AsInt() const
    {
        if (type == Type::Int) return i;
        if (type == Type::UInt) return static_cast<int64_t>(u);
        if (type == Type::Bool) return b ? 1 : 0;
        if (type == Type::Float) return static_cast<int64_t>(f);
        return 0;
    }
    uint64_t AsUInt() const { return type == Type::UInt ? u : static_cast<uint64_t>(AsInt()); }
    std::string AsStr() const
    {
        if (type == Type::Str || type == Type::Bin) return s;
        if (type == Type::UInt) return std::to_string(u);
        if (type == Type::Int) return std::to_string(i);
        return {};
    }
};

inline void PutBE(std::vector<uint8_t>& o, uint64_t v, int bytes)
{
    for (int k = bytes - 1; k >= 0; --k) o.push_back(static_cast<uint8_t>(v >> (k * 8)));
}

inline void Pack(const Value& v, std::vector<uint8_t>& o)
{
    switch (v.type) {
    case Value::Type::Nil: o.push_back(0xC0); break;
    case Value::Type::Bool: o.push_back(v.b ? 0xC3 : 0xC2); break;
    case Value::Type::UInt:
    case Value::Type::Int: {
        const int64_t x = v.type == Value::Type::UInt ? static_cast<int64_t>(v.u) : v.i;
        if (x >= 0 && x <= 0x7F) o.push_back(static_cast<uint8_t>(x));
        else if (x < 0 && x >= -32) o.push_back(static_cast<uint8_t>(x));
        else if (x >= 0 && x <= 0xFF) { o.push_back(0xCC); PutBE(o, x, 1); }
        else if (x >= 0 && x <= 0xFFFF) { o.push_back(0xCD); PutBE(o, x, 2); }
        else if (x >= 0 && x <= 0xFFFFFFFFll) { o.push_back(0xCE); PutBE(o, x, 4); }
        else if (x >= 0) { o.push_back(0xCF); PutBE(o, static_cast<uint64_t>(x), 8); }
        else if (x >= -128) { o.push_back(0xD0); PutBE(o, static_cast<uint8_t>(x), 1); }
        else if (x >= -32768) { o.push_back(0xD1); PutBE(o, static_cast<uint16_t>(x), 2); }
        else if (x >= INT32_MIN) { o.push_back(0xD2); PutBE(o, static_cast<uint32_t>(x), 4); }
        else { o.push_back(0xD3); PutBE(o, static_cast<uint64_t>(x), 8); }
        break;
    }
    case Value::Type::Float: {
        o.push_back(0xCB);
        uint64_t bits;
        std::memcpy(&bits, &v.f, 8);
        PutBE(o, bits, 8);
        break;
    }
    case Value::Type::Str: {
        const size_t n = v.s.size();
        if (n < 32) o.push_back(static_cast<uint8_t>(0xA0 | n));
        else if (n <= 0xFF) { o.push_back(0xD9); PutBE(o, n, 1); }
        else if (n <= 0xFFFF) { o.push_back(0xDA); PutBE(o, n, 2); }
        else { o.push_back(0xDB); PutBE(o, n, 4); }
        o.insert(o.end(), v.s.begin(), v.s.end());
        break;
    }
    case Value::Type::Bin:
        o.push_back(0xC6);
        PutBE(o, v.s.size(), 4);
        o.insert(o.end(), v.s.begin(), v.s.end());
        break;
    case Value::Type::Arr:
    case Value::Type::Map: {
        const size_t n = v.type == Value::Type::Map ? v.a.size() / 2 : v.a.size();
        const uint8_t fix = v.type == Value::Type::Map ? 0x80 : 0x90;
        if (n < 16) o.push_back(static_cast<uint8_t>(fix | n));
        else if (n <= 0xFFFF) { o.push_back(v.type == Value::Type::Map ? 0xDE : 0xDC); PutBE(o, n, 2); }
        else { o.push_back(v.type == Value::Type::Map ? 0xDF : 0xDD); PutBE(o, n, 4); }
        for (const Value& e : v.a) Pack(e, o);
        break;
    }
    }
}

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}

    bool Read(Value& v, int depth = 0)
    {
        if (depth > 64 || pos_ >= n_) return false;
        const uint8_t t = p_[pos_++];
        if (t <= 0x7F) { v = Value::Int(t); return true; }
        if (t >= 0xE0) { v = Value::Int(static_cast<int8_t>(t)); return true; }
        if ((t & 0xF0) == 0x90) return ReadArr(v, t & 0x0F, depth, false);
        if ((t & 0xF0) == 0x80) return ReadArr(v, t & 0x0F, depth, true);
        if ((t & 0xE0) == 0xA0) return ReadStr(v, t & 0x1F, Value::Type::Str);
        uint64_t x = 0;
        switch (t) {
        case 0xC0: v = Value(); return true;
        case 0xC2: v = Value(); v.type = Value::Type::Bool; v.b = false; return true;
        case 0xC3: v = Value(); v.type = Value::Type::Bool; v.b = true; return true;
        case 0xC4: return Be(1, x) && ReadStr(v, x, Value::Type::Bin);
        case 0xC5: return Be(2, x) && ReadStr(v, x, Value::Type::Bin);
        case 0xC6: return Be(4, x) && ReadStr(v, x, Value::Type::Bin);
        case 0xCA: {
            if (!Be(4, x)) return false;
            uint32_t b32 = static_cast<uint32_t>(x);
            float fl;
            std::memcpy(&fl, &b32, 4);
            v = Value(); v.type = Value::Type::Float; v.f = fl;
            return true;
        }
        case 0xCB: {
            if (!Be(8, x)) return false;
            v = Value(); v.type = Value::Type::Float;
            std::memcpy(&v.f, &x, 8);
            return true;
        }
        case 0xCC: if (!Be(1, x)) return false; v = Value::Int(static_cast<int64_t>(x)); return true;
        case 0xCD: if (!Be(2, x)) return false; v = Value::Int(static_cast<int64_t>(x)); return true;
        case 0xCE: if (!Be(4, x)) return false; v = Value::Int(static_cast<int64_t>(x)); return true;
        case 0xCF: if (!Be(8, x)) return false; v = Value(); v.type = Value::Type::UInt; v.u = x; return true;
        case 0xD0: if (!Be(1, x)) return false; v = Value::Int(static_cast<int8_t>(x)); return true;
        case 0xD1: if (!Be(2, x)) return false; v = Value::Int(static_cast<int16_t>(x)); return true;
        case 0xD2: if (!Be(4, x)) return false; v = Value::Int(static_cast<int32_t>(x)); return true;
        case 0xD3: if (!Be(8, x)) return false; v = Value::Int(static_cast<int64_t>(x)); return true;
        case 0xD9: return Be(1, x) && ReadStr(v, x, Value::Type::Str);
        case 0xDA: return Be(2, x) && ReadStr(v, x, Value::Type::Str);
        case 0xDB: return Be(4, x) && ReadStr(v, x, Value::Type::Str);
        case 0xDC: return Be(2, x) && ReadArr(v, x, depth, false);
        case 0xDD: return Be(4, x) && ReadArr(v, x, depth, false);
        case 0xDE: return Be(2, x) && ReadArr(v, x, depth, true);
        case 0xDF: return Be(4, x) && ReadArr(v, x, depth, true);
        default: return false;
        }
    }

private:
    bool Be(int bytes, uint64_t& x)
    {
        if (pos_ + bytes > n_) return false;
        x = 0;
        for (int k = 0; k < bytes; ++k) x = (x << 8) | p_[pos_++];
        return true;
    }
    bool ReadStr(Value& v, uint64_t n, Value::Type type)
    {
        if (n > n_ - pos_) return false;
        v = Value();
        v.type = type;
        v.s.assign(reinterpret_cast<const char*>(p_ + pos_), static_cast<size_t>(n));
        pos_ += static_cast<size_t>(n);
        return true;
    }
    bool ReadArr(Value& v, uint64_t n, int depth, bool map)
    {
        const uint64_t count = map ? n * 2 : n;
        if (count > n_ - pos_ || count > n_ - total_) return false;
        total_ += static_cast<size_t>(count);
        v = Value();
        v.type = map ? Value::Type::Map : Value::Type::Arr;
        v.a.resize(static_cast<size_t>(count));
        for (auto& e : v.a)
            if (!Read(e, depth + 1)) return false;
        return true;
    }

    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
    size_t total_ = 0;
};

}
