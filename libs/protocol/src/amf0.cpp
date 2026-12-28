#include <cstring>
#include "common.h"

namespace mymedia::protocol
{
namespace
{
constexpr uint8_t kNumber{0};
constexpr uint8_t kBoolean{1};
constexpr uint8_t kString{2};
constexpr uint8_t kObject{3};
constexpr uint8_t kNull{5};
constexpr uint8_t kUndefined{6};
constexpr uint8_t kReference{7};
constexpr uint8_t kArray{8};
constexpr uint8_t kObjectEnd{9};
constexpr uint8_t kStrictArray{10};
constexpr uint8_t kDate{11};
constexpr uint8_t kLongString{12};
constexpr uint8_t kUnsupported{13};
constexpr uint8_t kXmlDocument{15};
constexpr uint8_t kTypedObject{16};
constexpr std::size_t kMaxValues{65536};
constexpr unsigned kBitsPerByte{8};
constexpr std::size_t kShortLimit{std::numeric_limits<uint16_t>::max()};

struct Cursor
{
    const uint8_t* m_data{};
    std::size_t m_left{};
    const uint8_t* read(std::size_t count)
    {
        if (count > m_left)
            return nullptr;
        const uint8_t* begin{m_data};
        m_data += count;
        m_left -= count;
        return begin;
    }
    bool string(std::string& out, bool wide = false)
    {
        const uint8_t* length{read(wide ? sizeof(uint32_t) : sizeof(uint16_t))};
        if (!length)
            return false;
        const std::size_t size{wide ? read32(length) : read16(length)};
        const uint8_t* data{read(size)};
        if (!data)
            return false;
        out.assign(reinterpret_cast<const char*>(data), size);
        return true;
    }
};
} // namespace
Amf0Value Amf0Value::makeNumber(double n)
{
    Amf0Value v{};
    v.type = Type::Number;
    v.number = n;
    return v;
}
Amf0Value Amf0Value::makeBoolean(bool b)
{
    Amf0Value v{};
    v.type = Type::Boolean;
    v.boolean = b;
    return v;
}
Amf0Value Amf0Value::makeString(std::string s)
{
    Amf0Value v{};
    v.type = Type::String;
    v.string = std::move(s);
    return v;
}
Amf0Value Amf0Value::makeNull()
{
    return {};
}
Amf0Value Amf0Value::makeObject(Properties values)
{
    Amf0Value v{};
    v.type = Type::Object;
    v.object = std::move(values);
    return v;
}
Amf0Value Amf0Value::makeEcmaArray(Properties values)
{
    Amf0Value v{makeObject(std::move(values))};
    v.type = Type::EcmaArray;
    return v;
}
const Amf0Value* Amf0Value::find(const std::string& name) const
{
    for (const auto& entry : object)
        if (entry.first == name)
            return &entry.second;
    return nullptr;
}

Status Amf0Codec::encode(const std::vector<Amf0Value>& values, Bytes& out)
{
    struct Level
    {
        const Amf0Value* m_value{};
        std::size_t m_index{};
    };
    std::vector<Level> stack{};
    std::size_t root{};
    std::size_t count{};
    Bytes bytes{};
    while (root < values.size() || !stack.empty())
    {
        const Amf0Value* item{};
        if (stack.empty())
            item = &values[root++];
        else
        {
            Level& top{stack.back()};
            if (top.m_index == top.m_value->object.size())
            {
                put16(bytes, 0);
                bytes.push_back(kObjectEnd);
                stack.pop_back();
                continue;
            }
            const auto& entry{top.m_value->object[top.m_index++]};
            if (entry.first.size() > kShortLimit)
                return invalid("AMF key too long");
            put16(bytes, static_cast<uint32_t>(entry.first.size()));
            bytes.insert(bytes.end(), entry.first.begin(), entry.first.end());
            item = &entry.second;
        }
        if (++count > kMaxValues || bytes.size() > kMaxRtmpMessageBytes)
            return tooLarge();
        switch (item->type)
        {
        case Amf0Type::Number:
        {
            bytes.push_back(kNumber);
            uint64_t bits{};
            static_assert(sizeof(bits) == sizeof(item->number));
            std::memcpy(&bits, &item->number, sizeof(bits));
            for (std::size_t i{sizeof(bits)}; i > 0; --i)
                bytes.push_back(static_cast<uint8_t>(bits >> ((i - 1) * kBitsPerByte)));
            break;
        }
        case Amf0Type::Boolean:
            bytes.push_back(kBoolean);
            bytes.push_back(item->boolean);
            break;
        case Amf0Type::Null:
            bytes.push_back(kNull);
            break;
        case Amf0Type::String:
        {
            if (item->string.size() > kMaxRtmpMessageBytes - bytes.size())
                return tooLarge();
            const uint32_t size{static_cast<uint32_t>(item->string.size())};
            if (size > kShortLimit)
            {
                bytes.push_back(kLongString);
                put32(bytes, size);
            }
            else
            {
                bytes.push_back(kString);
                put16(bytes, size);
            }
            bytes.insert(bytes.end(), item->string.begin(), item->string.end());
            break;
        }
        case Amf0Type::Object:
        case Amf0Type::EcmaArray:
            if (stack.size() >= kMaxAmf0Depth)
                return invalid("AMF depth exceeded");
            if (item->type == Amf0Type::EcmaArray)
            {
                bytes.push_back(kArray);
                put32(bytes, static_cast<uint32_t>(item->object.size()));
            }
            else
                bytes.push_back(kObject);
            stack.push_back({item, 0});
            break;
        default:
            return invalid("Invalid AMF type");
        }
    }
    if (bytes.size() > kMaxRtmpMessageBytes)
        return tooLarge();
    out = std::move(bytes);
    return {};
}

Status Amf0Codec::decode(const uint8_t* data, std::size_t size, std::vector<Amf0Value>& out)
{
    if (!data && size)
        return invalid("Null AMF input");
    if (size > kMaxRtmpMessageBytes)
        return tooLarge();
    Cursor cursor{data, size};
    std::vector<Amf0Value> values{};
    // Strict arrays carry a count instead of key names and an object-end
    // marker. Keep both forms on the same bounded, iterative stack.
    struct Level
    {
        Amf0Value* m_parent{};
        bool m_strict{};
        uint32_t m_remaining{};
    };
    std::vector<Level> stack{};
    std::size_t count{};
    while (cursor.m_left || !stack.empty())
    {
        std::string key{};
        if (!stack.empty())
        {
            Level& level{stack.back()};
            if (level.m_strict)
            {
                if (!level.m_remaining)
                {
                    stack.pop_back();
                    continue;
                }
                --level.m_remaining;
                key = std::to_string(level.m_parent->object.size());
            }
            else if (!cursor.string(key))
                return invalid("Truncated AMF key");
        }
        const uint8_t* marker{cursor.read(1)};
        if (!marker)
            return invalid("Truncated AMF marker");
        if (*marker == kObjectEnd && !stack.empty() && !stack.back().m_strict && key.empty())
        {
            stack.pop_back();
            continue;
        }
        if (++count > kMaxValues)
            return tooLarge();
        Amf0Value& item{stack.empty() ? values.emplace_back() : stack.back().m_parent->object.emplace_back(std::move(key), Amf0Value{}).second};
        switch (*marker)
        {
        case kNumber:
        {
            const uint8_t* bytes{cursor.read(sizeof(double))};
            if (!bytes)
                return invalid("Truncated AMF number");
            uint64_t bits{};
            for (std::size_t i{}; i < sizeof(bits); ++i)
                bits = (bits << kBitsPerByte) | bytes[i];
            item.type = Amf0Type::Number;
            std::memcpy(&item.number, &bits, sizeof(bits));
            break;
        }
        case kBoolean:
        {
            const uint8_t* value{cursor.read(1)};
            if (!value)
                return invalid("Truncated AMF boolean");
            item = Amf0Value::makeBoolean(*value != 0);
            break;
        }
        case kString:
        case kLongString:
            item.type = Amf0Type::String;
            if (!cursor.string(item.string, *marker == kLongString))
                return invalid("Truncated AMF string");
            break;
        case kObject:
        case kArray:
        case kTypedObject:
            if (stack.size() >= kMaxAmf0Depth)
                return invalid("AMF depth exceeded");
            if (*marker == kArray && !cursor.read(sizeof(uint32_t)))
                return invalid("Truncated AMF array");
            if (*marker == kTypedObject && !cursor.string(item.string))
                return invalid("Truncated AMF typed object");
            item.type = *marker == kArray ? Amf0Type::EcmaArray : Amf0Type::Object;
            stack.push_back({&item, false, 0});
            break;
        case kStrictArray:
        {
            const uint8_t* bytes{cursor.read(sizeof(uint32_t))};
            if (!bytes || stack.size() >= kMaxAmf0Depth)
                return invalid("Invalid AMF strict array");
            const uint32_t elements{read32(bytes)};
            if (elements > kMaxValues - count || elements > cursor.m_left)
                return invalid("Invalid AMF array length");
            item.type = Amf0Type::EcmaArray;
            stack.push_back({&item, true, elements});
            break;
        }
        case kNull:
        case kUndefined:
        case kUnsupported:
            break;
        case kReference:
            if (!cursor.read(sizeof(uint16_t)))
                return invalid("Truncated AMF reference");
            break;
        case kDate:
            if (!cursor.read(sizeof(double) + sizeof(uint16_t)))
                return invalid("Truncated AMF date");
            break;
        case kXmlDocument:
            if (!cursor.string(item.string, true))
                return invalid("Truncated AMF XML");
            item.type = Amf0Type::String;
            break;
        default:
            return invalid("Unsupported AMF marker");
        }
    }
    if (!stack.empty())
        return invalid("Unterminated AMF object");
    out = std::move(values);
    return {};
}
} // namespace mymedia::protocol
