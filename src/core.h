// Hardware-free parts: text for the small screen, and the Messages API's streamed HTTP response.
// Kept apart from main.cpp so test/test_core.cpp can run them on a PC.
#pragma once
#include <ArduinoJson.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

// The built-in fonts are ASCII. Only the screen copy is converted: the history keeps the original UTF-8.
inline std::string toAscii(const std::string &in) {
  static const char *latin1[64] = {
      "A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I",
      "D", "N", "O", "O", "O", "O", "O", "x", "O", "U", "U", "U", "U", "Y", "Th", "ss",
      "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",
      "d", "n", "o", "o", "o", "o", "o", "/", "o", "u", "u", "u", "u", "y", "th", "y"};
  std::string out;
  for (size_t i = 0; i < in.size();) {
    uint8_t c = in[i];
    if (c < 0x80) {
      if (c == '\t') out += "  ";
      else if (c == '\n' || (c >= 32 && c < 127)) out += (char)c;
      i++;
      continue;
    }
    int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    if (n == 1 || i + n > in.size()) { out += '?'; i++; continue; }
    uint32_t cp = c & (0xFF >> (n + 1));
    for (int k = 1; k < n; k++) cp = cp << 6 | (in[i + k] & 0x3F);
    i += n;
    if (cp >= 0xC0 && cp <= 0xFF) { out += latin1[cp - 0xC0]; continue; }
    switch (cp) {
      case 0xA0: case 0x202F: case 0x2009: out += ' '; break;
      case 0xB0: out += "deg"; break;
      case 0xB7: case 0x2022: out += '*'; break;
      case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: out += '-'; break;
      case 0x2018: case 0x2019: out += '\''; break;
      case 0x201C: case 0x201D: out += '"'; break;
      case 0x2026: out += "..."; break;
      case 0x20AC: out += "EUR"; break;
      case 0x2190: out += "<-"; break;
      case 0x2192: out += "->"; break;
      case 0x2248: out += '~'; break;
      case 0x2260: out += "!="; break;
      case 0x2264: out += "<="; break;
      case 0x2265: out += ">="; break;
      case 0x200B: case 0x200D: case 0xFE0F: break;  // invisible
      default: out += '?';
    }
  }
  return out;
}

// Word wrap: calls line(start, length) for each screen line of s.
template <class F> void wrapText(const std::string &s, size_t cols, F line) {
  size_t i = 0;
  while (i < s.size()) {
    size_t nl = s.find('\n', i);
    size_t end = nl == std::string::npos ? s.size() : nl;
    if (end - i <= cols) {
      line(i, end - i);
      i = end + 1;
      continue;
    }
    size_t sp = s.rfind(' ', i + cols);
    if (sp == std::string::npos || sp <= i) {  // one long word
      line(i, cols);
      i += cols;
    } else {
      line(i, sp - i);
      i = sp + 1;
    }
  }
}

// Feed it the raw bytes of the HTTP/1.1 response; it undoes the chunking and reads the event stream.
class ResponseParser {
 public:
  std::function<void(const char *)> onText;
  int status = 0;
  bool done = false;      // message_stop, or the whole error body, has arrived
  bool bad = false;       // not HTTP, or broken chunking
  std::string stopReason, refusalCategory, error;
  int retryAfter = 0;
  uint32_t inputTokens = 0, outputTokens = 0;

  void feed(const uint8_t *d, size_t n) {
    for (size_t i = 0; i < n && !done && !bad; i++) byte((char)d[i]);
  }
  // The connection closed: an error body without a length ends here.
  void finish() {
    if (!done && status && status != 200 && st_ != HEAD) endBody();
  }

 private:
  enum { HEAD, BODY, CHUNK_SIZE, CHUNK_DATA, CHUNK_END } st_ = HEAD;
  static const size_t kMaxLine = 16384, kMaxError = 4096;
  std::string buf_, line_, err_;
  bool chunked_ = false, skip_ = false;
  long left_ = -1;

  void byte(char c) {
    switch (st_) {
      case HEAD:
        if (c == '\n') header();
        else if (c != '\r') { if (buf_.size() < 2048) buf_ += c; }
        break;
      case BODY:
        body(c);
        if (left_ > 0 && --left_ == 0) endBody();
        break;
      case CHUNK_SIZE:
        if (c == '\n') {
          char *e;
          left_ = strtol(buf_.c_str(), &e, 16);
          if (e == buf_.c_str() || left_ < 0) { bad = true; return; }
          buf_.clear();
          if (left_ == 0) endBody();
          else st_ = CHUNK_DATA;
        } else if (c != '\r') {
          if (buf_.size() > 64) bad = true;
          else buf_ += c;
        }
        break;
      case CHUNK_DATA:
        body(c);
        if (--left_ == 0) st_ = CHUNK_END;
        break;
      case CHUNK_END:
        if (c == '\n') st_ = CHUNK_SIZE;
        break;
    }
  }

  void header() {
    if (!status) {
      if (buf_.compare(0, 7, "HTTP/1.") || buf_.size() < 12) { bad = true; return; }
      status = atoi(buf_.c_str() + 9);
      if (status < 100) bad = true;
    } else if (buf_.empty()) {
      if (status < 200) { status = 0; return; }  // 1xx: the real response follows
      st_ = chunked_ ? CHUNK_SIZE : BODY;
      if (!chunked_ && left_ == 0) endBody();
      return;
    } else {
      size_t colon = buf_.find(':');
      if (colon != std::string::npos) {
        std::string k = buf_.substr(0, colon), v = buf_.substr(colon + 1);
        for (char &ch : k) ch = tolower(ch);
        for (char &ch : v) ch = tolower(ch);
        if (k == "transfer-encoding" && v.find("chunked") != std::string::npos) chunked_ = true;
        if (k == "content-length") left_ = atol(v.c_str());
        if (k == "retry-after") retryAfter = atoi(v.c_str());
      }
    }
    buf_.clear();
  }

  void body(char c) {
    if (status != 200) {
      if (err_.size() < kMaxError) err_ += c;
      return;
    }
    if (c == '\n') {
      if (!skip_ && line_.compare(0, 5, "data:") == 0) event(line_.c_str() + 5);
      line_.clear();
      skip_ = false;
    } else if (c != '\r' && !skip_) {
      // Only a thinking block's signature gets this long, and this client does not use it.
      if (line_.size() >= kMaxLine) { skip_ = true; line_.clear(); line_.shrink_to_fit(); }
      else line_ += c;
    }
  }

  void endBody() {
    if (status != 200) {
      JsonDocument d;
      if (!deserializeJson(d, err_)) error = d["error"]["message"] | "";
      if (error.empty()) error = "HTTP " + std::to_string(status);
      done = true;
    } else if (!done) {
      bad = true;  // the stream ended without message_stop
    }
  }

  void event(const char *json) {
    JsonDocument f;  // keep only what is used
    f["type"] = true;
    f["message"]["usage"]["input_tokens"] = true;
    f["delta"]["type"] = f["delta"]["text"] = f["delta"]["stop_reason"] = true;
    f["delta"]["stop_details"]["category"] = true;
    f["usage"]["output_tokens"] = true;
    f["error"]["message"] = true;
    JsonDocument d;
    if (deserializeJson(d, json, DeserializationOption::Filter(f))) return;
    std::string type = d["type"] | "";
    if (type == "content_block_delta") {
      if (!strcmp(d["delta"]["type"] | "", "text_delta") && onText) onText(d["delta"]["text"] | "");
    } else if (type == "message_start") {
      inputTokens = d["message"]["usage"]["input_tokens"] | 0u;
    } else if (type == "message_delta") {
      stopReason = d["delta"]["stop_reason"] | "";
      refusalCategory = d["delta"]["stop_details"]["category"] | "";
      outputTokens = d["usage"]["output_tokens"] | outputTokens;
    } else if (type == "message_stop") {
      done = true;
    } else if (type == "error") {
      error = d["error"]["message"] | "the API reported an error";
      done = true;
    }
  }
};
