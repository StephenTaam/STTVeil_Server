#include <boost/json.hpp>
#include <boost/json/src.hpp>
#include <jsoncpp/json/json.h>

#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace Json {
namespace {

Value fromBoost(const boost::json::value& value) {
    switch (value.kind()) {
        case boost::json::kind::null: return Value();
        case boost::json::kind::bool_: return Value(value.as_bool());
        case boost::json::kind::int64: return Value(static_cast<Int64>(value.as_int64()));
        case boost::json::kind::uint64: return Value(static_cast<UInt64>(value.as_uint64()));
        case boost::json::kind::double_: return Value(value.as_double());
        case boost::json::kind::string: return Value(std::string(value.as_string().c_str(), value.as_string().size()));
        case boost::json::kind::array: {
            Value out(arrayValue);
            for (const auto& item : value.as_array()) out.append(fromBoost(item));
            return out;
        }
        case boost::json::kind::object: {
            Value out(objectValue);
            for (const auto& item : value.as_object()) {
                out[std::string(item.key_c_str(), item.key().size())] = fromBoost(item.value());
            }
            return out;
        }
    }
    return Value();
}

boost::json::value toBoost(const Value& value) {
    if (value.isNull()) return nullptr;
    if (value.isObject()) {
        boost::json::object out;
        for (const auto& [key, child] : value.asObject()) out[key] = toBoost(child);
        return out;
    }
    if (value.isArray()) {
        boost::json::array out;
        out.reserve(value.asArray().size());
        for (const auto& child : value.asArray()) out.push_back(toBoost(child));
        return out;
    }
    if (value.isString()) return boost::json::string(value.asString());
    if (value.isBool()) return value.asBool();
    if (value.isInt64()) return value.asInt64();
    if (value.isUInt64()) return value.asUInt64();
    return value.asDouble();
}

std::string doubleToString(double value) {
    std::ostringstream out;
    out.precision(std::numeric_limits<double>::max_digits10);
    out << value;
    return out.str();
}

} // namespace

Value::Value() : storage_(nullptr) {}
Value::Value(ValueType type) : storage_(nullptr) {
    if (type == arrayValue) storage_ = Array{};
    else if (type == objectValue) storage_ = Object{};
    else if (type == stringValue) storage_ = std::string{};
    else if (type == booleanValue) storage_ = false;
    else if (type == intValue) storage_ = Int64{0};
    else if (type == uintValue) storage_ = UInt64{0};
    else if (type == realValue) storage_ = 0.0;
}
Value::Value(std::nullptr_t) : storage_(nullptr) {}
Value::Value(bool value) : storage_(value) {}
Value::Value(const char* value) : storage_(std::string(value ? value : "")) {}
Value::Value(const std::string& value) : storage_(value) {}
Value::Value(std::string&& value) : storage_(std::move(value)) {}
Value::Value(double value) : storage_(value) {}
Value::Value(float value) : storage_(static_cast<double>(value)) {}
Value::Value(Int64 value) : storage_(value) {}
Value::Value(UInt64 value) : storage_(value) {}
Value::Value(int value) : storage_(static_cast<Int64>(value)) {}
Value::Value(unsigned int value) : storage_(static_cast<UInt64>(value)) {}

Value& Value::operator=(std::nullptr_t) { storage_ = nullptr; return *this; }
Value& Value::operator=(bool value) { storage_ = value; return *this; }
Value& Value::operator=(const char* value) { storage_ = std::string(value ? value : ""); return *this; }
Value& Value::operator=(const std::string& value) { storage_ = value; return *this; }
Value& Value::operator=(std::string&& value) { storage_ = std::move(value); return *this; }
Value& Value::operator=(double value) { storage_ = value; return *this; }
Value& Value::operator=(float value) { storage_ = static_cast<double>(value); return *this; }
Value& Value::operator=(Int64 value) { storage_ = value; return *this; }
Value& Value::operator=(UInt64 value) { storage_ = value; return *this; }
Value& Value::operator=(int value) { storage_ = static_cast<Int64>(value); return *this; }
Value& Value::operator=(unsigned int value) { storage_ = static_cast<UInt64>(value); return *this; }

void Value::ensureObject() { if (!isObject()) storage_ = Object{}; }
void Value::ensureArray() { if (!isArray()) storage_ = Array{}; }
Value& Value::operator[](const std::string& key) { ensureObject(); return std::get<Object>(storage_)[key]; }
Value& Value::operator[](const char* key) { return (*this)[std::string(key ? key : "")]; }
const Value& Value::operator[](const std::string& key) const {
    if (!isObject()) return nullSingleton();
    const auto& object = std::get<Object>(storage_);
    const auto it = object.find(key);
    return it == object.end() ? nullSingleton() : it->second;
}
const Value& Value::operator[](const char* key) const { return (*this)[std::string(key ? key : "")]; }
Value& Value::operator[](ArrayIndex index) {
    ensureArray();
    auto& array = std::get<Array>(storage_);
    if (array.size() <= index) array.resize(static_cast<std::size_t>(index) + 1);
    return array[index];
}
const Value& Value::operator[](ArrayIndex index) const {
    if (!isArray()) return nullSingleton();
    const auto& array = std::get<Array>(storage_);
    return index < array.size() ? array[index] : nullSingleton();
}
Value& Value::operator[](int index) { return (*this)[static_cast<ArrayIndex>(index < 0 ? 0 : index)]; }
const Value& Value::operator[](int index) const { return (*this)[static_cast<ArrayIndex>(index < 0 ? 0 : index)]; }
void Value::append(const Value& value) { ensureArray(); std::get<Array>(storage_).push_back(value); }
void Value::append(Value&& value) { ensureArray(); std::get<Array>(storage_).push_back(std::move(value)); }

bool Value::isNull() const { return std::holds_alternative<std::nullptr_t>(storage_); }
bool Value::isArray() const { return std::holds_alternative<Array>(storage_); }
bool Value::isObject() const { return std::holds_alternative<Object>(storage_); }
bool Value::isString() const { return std::holds_alternative<std::string>(storage_); }
bool Value::isBool() const { return std::holds_alternative<bool>(storage_); }
bool Value::isInt64() const { return std::holds_alternative<Int64>(storage_); }
bool Value::isUInt64() const { return std::holds_alternative<UInt64>(storage_); }
bool Value::isDouble() const { return std::holds_alternative<double>(storage_); }

std::string Value::asString() const {
    if (isString()) return std::get<std::string>(storage_);
    if (isNull()) return {};
    if (isBool()) return std::get<bool>(storage_) ? "true" : "false";
    if (isInt64()) return std::to_string(std::get<Int64>(storage_));
    if (isUInt64()) return std::to_string(std::get<UInt64>(storage_));
    if (isDouble()) return doubleToString(std::get<double>(storage_));
    return writeString(StreamWriterBuilder{}, *this);
}
bool Value::asBool() const {
    if (isBool()) return std::get<bool>(storage_);
    if (isInt64()) return std::get<Int64>(storage_) != 0;
    if (isUInt64()) return std::get<UInt64>(storage_) != 0;
    return asString() == "true" || asString() == "1";
}
Int64 Value::asInt64() const {
    if (isInt64()) return std::get<Int64>(storage_);
    if (isUInt64()) return static_cast<Int64>(std::get<UInt64>(storage_));
    if (isDouble()) return static_cast<Int64>(std::get<double>(storage_));
    try { return std::stoll(asString()); } catch (...) { return 0; }
}
UInt64 Value::asUInt64() const {
    if (isUInt64()) return std::get<UInt64>(storage_);
    if (isInt64()) return static_cast<UInt64>(std::get<Int64>(storage_));
    if (isDouble()) return static_cast<UInt64>(std::get<double>(storage_));
    try { return std::stoull(asString()); } catch (...) { return 0; }
}
double Value::asDouble() const {
    if (isDouble()) return std::get<double>(storage_);
    if (isInt64()) return static_cast<double>(std::get<Int64>(storage_));
    if (isUInt64()) return static_cast<double>(std::get<UInt64>(storage_));
    try { return std::stod(asString()); } catch (...) { return 0.0; }
}
ArrayIndex Value::size() const {
    if (isArray()) return static_cast<ArrayIndex>(std::get<Array>(storage_).size());
    if (isObject()) return static_cast<ArrayIndex>(std::get<Object>(storage_).size());
    return 0;
}
const Value::Object& Value::asObject() const { return std::get<Object>(storage_); }
const Value::Array& Value::asArray() const { return std::get<Array>(storage_); }
Value::Object& Value::asObject() { ensureObject(); return std::get<Object>(storage_); }
Value::Array& Value::asArray() { ensureArray(); return std::get<Array>(storage_); }
const Value& Value::nullSingleton() { static const Value nullValueInstance; return nullValueInstance; }

bool parseFromStream(const CharReaderBuilder&, std::istream& stream, Value* root, std::string* errs) {
    try {
        std::ostringstream buffer;
        buffer << stream.rdbuf();
        boost::system::error_code error;
        const auto parsed = boost::json::parse(buffer.str(), error);
        if (error) {
            if (errs) *errs = error.message();
            return false;
        }
        if (root) *root = fromBoost(parsed);
        if (errs) errs->clear();
        return true;
    } catch (const std::exception& exception) {
        if (errs) *errs = exception.what();
        return false;
    }
}

std::string writeString(const StreamWriterBuilder&, const Value& root) {
    return boost::json::serialize(toBoost(root)) + "\n";
}

} // namespace Json
