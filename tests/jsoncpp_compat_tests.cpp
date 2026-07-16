#include <jsoncpp/json/json.h>
#include <cassert>
#include <sstream>
#include <string>

int main() {
    Json::Value root;
    root["ok"] = true;
    root["number"] = Json::Int64{42};
    root["items"] = Json::Value(Json::arrayValue);
    root["items"].append("hello");

    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    const std::string encoded = Json::writeString(writer, root);

    Json::Value decoded;
    Json::CharReaderBuilder reader;
    std::string errors;
    std::istringstream input(encoded);
    assert(Json::parseFromStream(reader, input, &decoded, &errors));
    assert(decoded["ok"].asBool());
    assert(decoded["number"].asInt64() == 42);
    assert(decoded["items"][0].asString() == "hello");
    return 0;
}
