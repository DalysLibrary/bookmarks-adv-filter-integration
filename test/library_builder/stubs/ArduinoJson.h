#pragma once

// LibraryBuilder uses ArduinoJson only to read ao3Folder from the AvesO3
// settings file. The firmware gets the real library through platformio.ini;
// this small host-test double keeps the upstream CMake test isolated from
// PlatformIO's package directory.

#include <cstddef>
#include <string>

class JsonVariantConst {
 public:
  explicit JsonVariantConst(const std::string* value) : value_(value) {}

  const char* operator|(const char* fallback) const {
    return value_ == nullptr ? fallback : value_->c_str();
  }

 private:
  const std::string* value_;
};

class JsonDocument {
 public:
  JsonVariantConst operator[](const char* key) const {
    return std::string(key) == "ao3Folder" && hasAo3Folder_ ? JsonVariantConst(&ao3Folder_) : JsonVariantConst(nullptr);
  }

 private:
  friend int deserializeJson(JsonDocument& doc, const std::string& json);

  bool hasAo3Folder_ = false;
  std::string ao3Folder_;
};

inline int deserializeJson(JsonDocument& doc, const std::string& json) {
  constexpr char key[] = "\"ao3Folder\"";
  const size_t keyPos = json.find(key);
  if (keyPos == std::string::npos) return 1;

  const size_t colonPos = json.find(':', keyPos + sizeof(key) - 1);
  if (colonPos == std::string::npos) return 1;
  const size_t valueStart = json.find('"', colonPos + 1);
  if (valueStart == std::string::npos) return 1;

  std::string value;
  bool escaped = false;
  for (size_t i = valueStart + 1; i < json.size(); ++i) {
    const char c = json[i];
    if (escaped) {
      value.push_back(c);
      escaped = false;
    } else if (c == '\\') {
      escaped = true;
    } else if (c == '"') {
      doc.ao3Folder_ = std::move(value);
      doc.hasAo3Folder_ = true;
      return 0;
    } else {
      value.push_back(c);
    }
  }
  return 1;
}