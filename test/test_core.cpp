// Runs on the PC: test/run.sh
#include "../src/core.h"
#include <cstdio>
#include <vector>
static int fails = 0, checks = 0;
#define CHECK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static std::string chunk(const std::string &b, size_t n) {
  std::string o; char h[16];
  for (size_t i = 0; i < b.size(); i += n) {
    std::string p = b.substr(i, n);
    snprintf(h, sizeof h, "%zx\r\n", p.size()); o += h + p + "\r\n";
  }
  return o + "0\r\n\r\n";
}
struct Run { ResponseParser p; std::string text; };
static void run(Run &r, const std::string &raw, size_t step) {
  r.p.onText = [&](const char *t) { r.text += t; };
  for (size_t i = 0; i < raw.size(); i += step)
    r.p.feed((const uint8_t *)raw.data() + i, std::min(step, raw.size() - i));
  r.p.finish();
}
static std::string ev(const std::string &j) { return "event: x\ndata: " + j + "\n\n"; }
static std::vector<std::string> wrap(const std::string &s, size_t c) {
  std::vector<std::string> v; wrapText(s, c, [&](size_t a, size_t n) { v.push_back(s.substr(a, n)); }); return v;
}

int main() {
  const std::string H = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
  std::string start = ev(R"({"type":"message_start","message":{"id":"m","usage":{"input_tokens":25,"output_tokens":1}}})");
  std::string body = start +
    ev(R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})") +
    ev(R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":")" + std::string(40000, 'A') + "\"}}") +
    ev(R"({"type":"ping"})") +
    ev(R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Hi \"you\"\n"}})") +
    ev(R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"caf\u00e9 data: x"}})") +
    ev(R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":12}})") +
    ev(R"({"type":"message_stop"})");
  for (size_t cs : {1, 7, 100, 5000}) for (size_t step : {1, 3, 1024}) {
    Run r; run(r, H + chunk(body, cs), step);
    CHECK(r.p.done && !r.p.bad && r.p.status == 200);
    CHECK(r.text == "Hi \"you\"\ncaf\xc3\xa9 data: x");
    CHECK(r.p.stopReason == "end_turn" && r.p.inputTokens == 25 && r.p.outputTokens == 12);
  }
  { Run r; run(r, H + chunk(start + ev(R"({"type":"message_delta","delta":{"stop_reason":"refusal","stop_details":{"type":"refusal","category":"cyber"}},"usage":{"output_tokens":0}})") + ev(R"({"type":"message_stop"})"), 50), 9);
    CHECK(r.p.done && r.p.stopReason == "refusal" && r.p.refusalCategory == "cyber"); }
  { Run r; run(r, H + chunk(start + ev(R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})"), 50), 9);
    CHECK(r.p.done && r.p.error == "Overloaded"); }
  { std::string e = R"({"type":"error","error":{"type":"authentication_error","message":"invalid x-api-key"}})";
    Run r; run(r, "HTTP/1.1 401 Unauthorized\r\nContent-Length: " + std::to_string(e.size()) + "\r\n\r\n" + e, 5);
    CHECK(r.p.done && r.p.status == 401 && r.p.error == "invalid x-api-key");
    Run q; run(q, "HTTP/1.1 429 Too Many\r\nRetry-After: 30\r\n\r\n" + e, 5);  // ends by closing
    CHECK(q.p.done && q.p.retryAfter == 30); }
  { Run r; run(r, "HTTP/1.1 502 Bad\r\nContent-Length: 6\r\n\r\n<html>", 2); CHECK(r.p.done && r.p.error == "HTTP 502"); }
  { Run r; run(r, H + chunk(start, 50), 9); CHECK(r.p.bad && !r.p.done); }         // cut short
  { Run r; run(r, "garbage\r\n\r\n", 3); CHECK(r.p.bad); }
  { Run r; run(r, H + "zz\r\nabc", 3); CHECK(r.p.bad); }

  CHECK(toAscii("\xe2\x80\x9chi\xe2\x80\x9d \xe2\x80\x94 caf\xc3\xa9\t\xe2\x80\xa6") == "\"hi\" - cafe  ...");
  CHECK(toAscii("\xf0\x9f\x98\x80!") == "?!");
  CHECK(toAscii("a\xe2\x80") == "a??");
  CHECK((wrap("hello big world", 9) == std::vector<std::string>{"hello big", "world"}));
  CHECK((wrap("abcdefghij", 4) == std::vector<std::string>{"abcd", "efgh", "ij"}));
  CHECK((wrap("a\n\nb", 10) == std::vector<std::string>{"a", "", "b"}));
  CHECK((wrap("abcd efgh", 4) == std::vector<std::string>{"abcd", "efgh"}));
  CHECK(wrap("", 5).empty());
  printf("%d checks, %d failed\n", checks, fails);
  return fails != 0;
}
