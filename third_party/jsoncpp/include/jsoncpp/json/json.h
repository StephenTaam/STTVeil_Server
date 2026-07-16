#pragma once

#include <cstdint>
#include <istream>
#include <map>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace Json {

using Int64 = std::int64_t;
using UInt64 = std::uint64_t;
using ArrayIndex = unsigned int;

enum ValueType {
    nullValue = 0,
    intValue,
    uintValue,
    realValue,
    stringValue,
    booleanValue,
    arrayValue,
    objectValue
};

class Value {
public:
    using Object = std::map<std::string, Value>;
    using Array = std::vector<Value>;

    Value();
    explicit Value(ValueType type);
    Value(std::nullptr_t);
    Value(bool value);
    Value(const char* value);
    Value(const std::string& value);
    Value(std::string&& value);
    Value(double value);
    Value(float value);
    Value(Int64 value);
    Value(UInt64 value);
    Value(int value);
    Value(unsigned int value);

    Value& operator=(std::nullptr_t);
    Value& operator=(bool value);
    Value& operator=(const char* value);
    Value& operator=(const std::string& value);
    Value& operator=(std::string&& value);
    Value& operator=(double value);
    Value& operator=(float value);
    Value& operator=(Int64 value);
    Value& operator=(UInt64 value);
    Value& operator=(int value);
    Value& operator=(unsigned int value);

    Value& operator[](const std::string& key);
    Value& operator[](const char* key);
    const Value& operator[](const std::string& key) const;
    const Value& operator[](const char* key) const;
    Value& operator[](ArrayIndex index);
    const Value& operator[](ArrayIndex index) const;
    Value& operator[](int index);
    const Value& operator[](int index) const;

    void append(const Value& value);
    void append(Value&& value);

    bool isNull() const;
    bool isArray() const;
    bool isObject() const;
    bool isString() const;
    bool isBool() const;
    bool isInt64() const;
    bool isUInt64() const;
    bool isDouble() const;

    std::string asString() const;
    bool asBool() const;
    Int64 asInt64() const;
    UInt64 asUInt64() const;
    double asDouble() const;
    ArrayIndex size() const;

    const Object& asObject() const;
    const Array& asArray() const;
    Object& asObject();
    Array& asArray();

private:
    using Storage = std::variant<std::nullptr_t, Int64, UInt64, double,
                                 std::string, bool, Array, Object>;
    Storage storage_;

    static const Value& nullSingleton();
    void ensureObject();
    void ensureArray();
};

class StreamWriterBuilder {
public:
    std::string& operator[](const std::string& key) { return settings_[key]; }
    const std::map<std::string, std::string>& settings() const { return settings_; }
private:
    std::map<std::string, std::string> settings_;
};

class CharReaderBuilder {};

bool parseFromStream(const CharReaderBuilder& builder, std::istream& stream,
                     Value* root, std::string* errs);
std::string writeString(const StreamWriterBuilder& builder, const Value& root);

} // namespace Json
