// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace rgw::tier::transition {

// Detect duplicate fields before storing values. A general JSON object map can
// silently replace earlier values, which changes the configuration contract.
enum class JsonType { String, Number, Boolean, StringArray };

struct JsonVal {
  JsonType type;
  std::variant<std::string, uint64_t, bool, std::vector<std::string>> data;
};

class StrictJsonParser {
 public:
  explicit StrictJsonParser(std::string_view json) : src_(json) {}

  bool parse(std::unordered_map<std::string, JsonVal>& out, std::string& err) {
    skip_whitespace();
    if (pos_ >= src_.size() || src_[pos_] != '{') {
      err = "expected '{' at start of JSON object";
      return false;
    }
    pos_++;  // skip '{'

    std::set<std::string> seen_keys;

    while (true) {
      skip_whitespace();
      if (pos_ >= src_.size()) {
        err = "unexpected end of input inside JSON object";
        return false;
      }
      if (src_[pos_] == '}') {
        pos_++;
        break;
      }

      std::string key;
      if (!parse_string(key, err)) {
        return false;
      }

      if (seen_keys.find(key) != seen_keys.end()) {
        err = "duplicate key: " + key;
        return false;
      }
      seen_keys.insert(key);

      skip_whitespace();
      if (pos_ >= src_.size() || src_[pos_] != ':') {
        err = "expected ':' after key '" + key + "'";
        return false;
      }
      pos_++;  // skip ':'

      skip_whitespace();
      if (pos_ >= src_.size()) {
        err = "unexpected end of input after key '" + key + "'";
        return false;
      }

      JsonVal val;
      if (src_[pos_] == '"') {
        std::string s;
        if (!parse_string(s, err)) {
          return false;
        }
        val.type = JsonType::String;
        val.data = std::move(s);
      } else if (src_[pos_] == '[') {
        std::vector<std::string> arr;
        if (!parse_string_array(arr, err)) {
          return false;
        }
        val.type = JsonType::StringArray;
        val.data = std::move(arr);
      } else if (src_[pos_] == 't' || src_[pos_] == 'f') {
        bool b = false;
        if (!parse_boolean(b, err)) {
          return false;
        }
        val.type = JsonType::Boolean;
        val.data = b;
      } else if (std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
        uint64_t n = 0;
        if (!parse_number(n, err)) {
          return false;
        }
        val.type = JsonType::Number;
        val.data = n;
      } else {
        err = "unsupported value or invalid JSON token at character '";
        err += src_[pos_];
        err += "'";
        return false;
      }

      out[key] = std::move(val);

      skip_whitespace();
      if (pos_ >= src_.size()) {
        err = "unexpected end of input; expected ',' or '}'";
        return false;
      }
      if (src_[pos_] == ',') {
        pos_++;
        skip_whitespace();
        if (pos_ < src_.size() && src_[pos_] == '}') {
          err = "trailing comma before '}' is forbidden";
          return false;
        }
      } else if (src_[pos_] == '}') {
        pos_++;
        break;
      } else {
        err = "expected ',' or '}' after value";
        return false;
      }
    }

    skip_whitespace();
    if (pos_ < src_.size()) {
      err = "trailing data after closing '}'";
      return false;
    }
    return true;
  }

 private:
  void skip_whitespace() {
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        pos_++;
      } else {
        break;
      }
    }
  }

  bool parse_string(std::string& out, std::string& err) {
    if (pos_ >= src_.size() || src_[pos_] != '"') {
      err = "expected '\"' at start of string";
      return false;
    }
    pos_++;  // skip '"'

    out.clear();
    while (pos_ < src_.size()) {
      const char c = src_[pos_++];
      if (c == '"') {
        return true;
      }
      if (static_cast<unsigned char>(c) < 0x20) {
        err = "unescaped control character in string";
        return false;
      }
      if (c == '\\') {
        if (pos_ >= src_.size()) {
          err = "unexpected end of string after escape '\\'";
          return false;
        }
        const char esc = src_[pos_++];
        switch (esc) {
          case '"':
            out.push_back('"');
            break;
          case '\\':
            out.push_back('\\');
            break;
          case '/':
            out.push_back('/');
            break;
          case 'b':
            out.push_back('\b');
            break;
          case 'f':
            out.push_back('\f');
            break;
          case 'n':
            out.push_back('\n');
            break;
          case 'r':
            out.push_back('\r');
            break;
          case 't':
            out.push_back('\t');
            break;
          case 'u':
            err = "unicode escape sequence '\\u' is forbidden in configuration";
            return false;
          default:
            err = std::string("invalid escape sequence '\\") + esc + "'";
            return false;
        }
      } else {
        out.push_back(c);
      }
    }
    err = "unterminated string";
    return false;
  }

  bool parse_boolean(bool& out, std::string& err) {
    if (src_.substr(pos_, 4) == "true") {
      out = true;
      pos_ += 4;
      return true;
    }
    if (src_.substr(pos_, 5) == "false") {
      out = false;
      pos_ += 5;
      return true;
    }
    err = "invalid boolean literal (expected 'true' or 'false')";
    return false;
  }

  bool parse_number(uint64_t& out, std::string& err) {
    if (src_[pos_] == '0') {
      // Single 0 is allowed, but leading zero followed by digits is rejected
      if (pos_ + 1 < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_ + 1]))) {
        err = "leading zeros are forbidden in numeric literals";
        return false;
      }
      pos_++;
      out = 0;
      if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) {
        err = "floating point numbers are forbidden in configuration";
        return false;
      }
      return true;
    }

    uint64_t val = 0;
    while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
      const uint64_t d = static_cast<uint64_t>(src_[pos_] - '0');
      pos_++;
      // Overflow check before val = val * 10 + d
      if (val > (UINT64_MAX - d) / 10) {
        err = "numeric literal overflow (exceeds uint64_t)";
        return false;
      }
      val = val * 10 + d;
    }

    if (pos_ < src_.size() && (src_[pos_] == '.' || src_[pos_] == 'e' || src_[pos_] == 'E')) {
      err = "floating point numbers are forbidden in configuration";
      return false;
    }
    out = val;
    return true;
  }

  bool parse_string_array(std::vector<std::string>& out, std::string& err) {
    if (pos_ >= src_.size() || src_[pos_] != '[') {
      err = "expected '[' at start of array";
      return false;
    }
    pos_++;  // skip '['

    while (true) {
      skip_whitespace();
      if (pos_ >= src_.size()) {
        err = "unexpected end of array";
        return false;
      }
      if (src_[pos_] == ']') {
        pos_++;
        break;
      }
      if (src_[pos_] != '"') {
        err = "only string elements are permitted in configuration arrays";
        return false;
      }
      std::string s;
      if (!parse_string(s, err)) {
        return false;
      }
      out.push_back(std::move(s));

      skip_whitespace();
      if (pos_ >= src_.size()) {
        err = "unexpected end of array; expected ',' or ']'";
        return false;
      }
      if (src_[pos_] == ',') {
        pos_++;
        skip_whitespace();
        if (pos_ < src_.size() && src_[pos_] == ']') {
          err = "trailing comma in array is forbidden";
          return false;
        }
      } else if (src_[pos_] == ']') {
        pos_++;
        break;
      } else {
        err = "expected ',' or ']' in array";
        return false;
      }
    }
    return true;
  }

  std::string_view src_;
  size_t pos_{0};
};

}  // namespace rgw::tier::transition
