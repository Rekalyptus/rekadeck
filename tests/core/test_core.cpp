// Unit tests for the device core (firmware/lib/rekacore), run against FakeHal. No framework: each TEST registers
// itself, CHECK records a failure and carries on. Build and run: cmake -S tests/core -B build/core && ctest.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <algorithm>

#include "api.h"
#include "device.h"
#include "fake_hal.h"
#include "keys.h"
#include "store.h"
#include "vendor/ArduinoJson.h"

static int g_failures = 0, g_checks = 0;
#define CHECK(cond)                                                                 \
  do {                                                                              \
    g_checks++;                                                                     \
    if (!(cond)) {                                                                  \
      g_failures++;                                                                 \
      std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                 \
    }                                                                               \
  } while (0)

struct TestCase { const char* name; void (*fn)(); };
static std::vector<TestCase>& registry() { static std::vector<TestCase> r; return r; }
struct Reg { Reg(const char* n, void (*f)()) { registry().push_back({n, f}); } };
#define TEST(name) static void name(); static Reg reg_##name(#name, name); static void name()

using reka::HttpResult;

static const uint64_t MIN = 60000, HOUR = 60 * MIN, DAY = 24 * HOUR;
static const std::string SHA(64, 'a');

// ------------------------------------------------------------------ helpers
static void linked(FakeHal& h) {
  h.settings["ssid"] = "Home";
  h.settings["pass"] = "secret";
  h.settings["server"] = "https://deck.example";
  h.settings["token"] = "tok";
  h.pwr.gauge = true;
  h.pwr.pct = 80;
  h.pwr.mv = 3950;
  h.pwr.usb = false;
}

struct HelloOpts {
  uint64_t server_ms = 400 * DAY + 30 * MIN;   // 00:30 UTC: the next midnight is far off, so it doesn't cap timers
  int due_now = 13;
  int due_device = -1;                          // -1: leave it out, like an older server
  std::string firmware;                         // version on offer, "" for none
  std::string settings = "{\"wake_every_min\":240,\"utc_offset_min\":0}";
  bool stale = false;
  std::string lock;                             // the lock block, "" to leave it out like a server before 0.5.0
};

static std::string helloJson(const HelloOpts& o) {
  std::string s = "{\"server_ms\":" + std::to_string(o.server_ms) + ",\"version\":1,\"stale\":" +
                  (o.stale ? "true" : "false") + ",\"due_now\":" + std::to_string(o.due_now) + ",\"due_today\":20";
  if (o.due_device >= 0) s += ",\"due_device\":" + std::to_string(o.due_device);
  if (!o.firmware.empty())
    s += ",\"firmware\":{\"version\":\"" + o.firmware + "\",\"url\":\"/api/device/firmware/" + o.firmware +
         "\",\"size\":1200000,\"sha256\":\"" + SHA + "\"}";
  if (!o.lock.empty()) s += ",\"lock\":" + o.lock;
  return s + ",\"settings\":" + o.settings + "}";
}

static std::function<HttpResult(const std::string&, const std::string&, const std::string&)> serverWith(HelloOpts o) {
  return [o](const std::string&, const std::string& url, const std::string&) {
    HttpResult r;
    if (url.find("/hello") != std::string::npos) { r.status = 200; r.body = helloJson(o); }
    else if (url.find("/unlink") != std::string::npos) { r.status = 200; r.body = "{}"; }
    else if (url.find("/reviews") != std::string::npos) { r.status = 200; r.body = "{\"accepted\":[]}"; }
    else { r.status = 404; }
    return r;
  };
}

// A timer wake: setup() checks in and goes back to sleep (or restarts into new firmware) without any loop() call
static void timerWake(FakeHal& h) {
  h.timer_wake = true;
  h.wake_keys = 0;
  h.slept = h.restarted = false;
  reka::Device d(h);
  d.setup();
}

static bool between(int64_t v, uint64_t lo, uint64_t hi) { return v >= (int64_t)lo && v <= (int64_t)hi; }

// ------------------------------------------------------------------ keys
static reka::Ev feed(reka::Keys& k, uint32_t& t, uint8_t raw, uint32_t ms) {
  reka::Ev last = reka::Ev::None;
  for (uint32_t i = 0; i < ms; i += 10) {
    k.poll(t += 10, raw);
    for (reka::Ev e = k.next(); e != reka::Ev::None; e = k.next()) last = e;
  }
  return last;
}

TEST(keys_tap_hold_and_chord) {
  reka::Keys k;
  uint32_t t = 1000;
  CHECK(feed(k, t, 0x04, 60) == reka::Ev::K3);            // keys 2 and 3 act as soon as they go down
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);
  CHECK(feed(k, t, 0x01, 60) == reka::Ev::None);          // key 1 waits for the release...
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::K1);            // ...so a hold can still become undo
  CHECK(feed(k, t, 0x01, 1100) == reka::Ev::Hold1);
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);          // the release after a hold is not also a tap
  CHECK(feed(k, t, 0x09, 2200) == reka::Ev::Menu);        // 1 and 4 together
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);
  CHECK(feed(k, t, 0x02, 10) == reka::Ev::None);          // a 10 ms blip is bounce, not a press
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);
}

TEST(keys_a_second_tap_during_a_refresh_still_counts) {
  // Key 3 reveals and is still down when the refresh starts; it's let go and tapped again before the device looks.
  // Polls only see "held" throughout, but the board counted the second press.
  reka::Keys k;
  uint32_t t = 0;
  CHECK(feed(k, t, 0x04, 60) == reka::Ev::K3);
  k.poll(t += 750, 0x04, 0x04);   // after the refresh: still reads held, one new press
  CHECK(k.next() == reka::Ev::K3);
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);

  // key 1 fires on release: the unseen release ends the first tap, the second ends with the real release
  CHECK(feed(k, t, 0x01, 60) == reka::Ev::None);
  k.poll(t += 750, 0x01, 0x01);
  CHECK(k.next() == reka::Ev::K1);
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::K1);

  // a first press noticed late (the key was up before) is just a press, not two
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);
  k.poll(t += 10, 0x04, 0x04);
  CHECK(feed(k, t, 0x04, 40) == reka::Ev::K3);
  CHECK(k.next() == reka::Ev::None);
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);
}

TEST(keys_wake_key_is_ignored_until_released) {
  reka::Keys k;
  k.ignoreUntilReleased();
  uint32_t t = 0;
  CHECK(feed(k, t, 0x04, 200) == reka::Ev::None);
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);
  CHECK(feed(k, t, 0x04, 60) == reka::Ev::K3);
}

TEST(keys_menu_chord_held_through_the_wake_opens_the_menu) {
  reka::Keys k;
  k.ignoreUntilReleased();
  uint32_t t = 5000;
  CHECK(feed(k, t, 0x09, 100) == reka::Ev::Menu);   // held since before the boot: no second 2 s wait
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::None);    // and letting go isn't also K1 or K4
  CHECK(feed(k, t, 0x01, 60) == reka::Ev::None);    // the keys work normally after it
  CHECK(feed(k, t, 0x00, 60) == reka::Ev::K1);

  reka::Keys j;                                      // key 1 woke it, key 4 joined later: an ordinary 2 s hold
  j.ignoreUntilReleased();
  t = 5000;
  CHECK(feed(j, t, 0x01, 300) == reka::Ev::None);
  CHECK(feed(j, t, 0x09, 1500) == reka::Ev::None);
  CHECK(feed(j, t, 0x09, 600) == reka::Ev::Menu);
  CHECK(feed(j, t, 0x00, 60) == reka::Ev::None);

  reka::Keys i;                                      // the chord let go early fires nothing
  i.ignoreUntilReleased();
  t = 5000;
  CHECK(feed(i, t, 0x01, 300) == reka::Ev::None);
  CHECK(feed(i, t, 0x09, 500) == reka::Ev::None);
  CHECK(feed(i, t, 0x00, 60) == reka::Ev::None);
}

// ------------------------------------------------------------------ settings
TEST(settings_are_clamped_to_safe_ranges) {
  reka::Settings s;
  s.parse("{\"wake_every_min\":1,\"batch_limit\":300,\"idle_s\":5,\"utc_offset_min\":-2000,\"again_gap\":0}");
  CHECK(s.wake_every_min == 30);
  CHECK(s.batch_limit == 100);
  CHECK(s.idle_s == 20);
  CHECK(s.utc_offset_min == -840);
  CHECK(s.again_gap == 1);
  s.parse("{\"wake_every_min\":\"often\",\"checkin_every\":7}");   // not a number: the old value stays
  CHECK(s.wake_every_min == 30);
  CHECK(s.checkin_every == 7);
  s.parse("not json");
  CHECK(s.checkin_every == 7);
}

// ------------------------------------------------------------------ power
TEST(empty_battery_at_boot_sleeps_on_keys_without_touching_the_radio) {
  FakeHal h;
  linked(h);
  h.pwr.pct = 2;
  h.server = serverWith({});
  timerWake(h);
  CHECK(h.slept && h.sleep_timer == 0);
  CHECK(h.calls.empty() && h.wifi_joins == 0);
  CHECK(h.logged("charge me"));
}

TEST(a_brownout_boot_does_not_try_wifi_again) {
  FakeHal h;
  linked(h);
  h.browned = true;
  h.server = serverWith({});
  timerWake(h);
  CHECK(h.slept && h.sleep_timer == 0);
  CHECK(h.wifi_joins == 0);
}

TEST(on_usb_a_brownout_or_low_gauge_does_not_stop_it) {
  FakeHal h;
  linked(h);
  h.pwr.pct = 1;
  h.pwr.usb = true;
  h.server = serverWith({});
  timerWake(h);
  CHECK(h.count("/hello") == 1);
}

TEST(a_weak_battery_skips_wifi_but_is_not_a_failed_sync) {
  FakeHal h;
  linked(h);
  h.pwr.mv = 3500;   // above the cutoff, below what Wi-Fi bursts need
  h.server = serverWith({});
  timerWake(h);
  CHECK(h.wifi_joins == 0 && h.calls.empty());
  CHECK(h.state.fail_streak == 0);
  CHECK(h.slept && h.sleep_timer > 0);
  CHECK(h.logged("no wi-fi until it's charged"));
}

// ------------------------------------------------------------------ check-ins
TEST(an_unreachable_server_is_tried_once_per_wake_and_backs_off) {
  FakeHal h;
  linked(h);
  h.server = [](const std::string&, const std::string&, const std::string&) { return HttpResult{}; };   // no answer
  timerWake(h);
  CHECK(h.count("/hello") == 1);   // not a second try on the way to sleep
  CHECK(h.state.fail_streak == 1);
  CHECK(between(h.sleep_timer, 8 * HOUR, 8 * HOUR + 48 * MIN));   // 4 h doubled, plus up to 10% jitter
  timerWake(h);
  CHECK(h.state.fail_streak == 2);
  CHECK(between(h.sleep_timer, 12 * HOUR, 12 * HOUR + 72 * MIN));
  h.server = serverWith({});
  timerWake(h);
  CHECK(h.state.fail_streak == 0);
  CHECK(between(h.sleep_timer, 4 * HOUR, 4 * HOUR + 24 * MIN));
}

TEST(the_midnight_wake_is_spread_over_half_an_hour) {
  HelloOpts o;
  o.server_ms = 400 * DAY + 23 * HOUR;   // 11 PM: midnight is an hour away
  std::vector<int64_t> timers;
  for (uint32_t seed = 1; seed < 40; seed++) {
    FakeHal h;
    linked(h);
    h.rng = seed * 7919;
    h.server = serverWith(o);
    timerWake(h);
    timers.push_back(h.sleep_timer);
  }
  int64_t lo = timers[0], hi = timers[0];
  for (auto t : timers) { lo = std::min(lo, t); hi = std::max(hi, t); }
  CHECK(lo >= (int64_t)(HOUR + MIN));
  CHECK(hi <= (int64_t)(HOUR + 31 * MIN));
  CHECK(hi - lo > 10 * MIN);   // actually spread, not all at 12:01
}

TEST(due_device_splits_the_count_and_old_servers_still_work) {
  FakeHal h;
  linked(h);
  HelloOpts o;
  o.due_now = 13;
  o.due_device = 11;
  h.server = serverWith(o);
  timerWake(h);
  CHECK(h.state.due_now == 11);
  CHECK(h.state.due_app == 2);

  FakeHal old;
  linked(old);
  HelloOpts p;
  p.due_now = 13;   // no due_device at all
  old.server = serverWith(p);
  timerWake(old);
  CHECK(old.state.due_now == 13);
  CHECK(old.state.due_app == 0);

  FakeHal bad;
  linked(bad);
  HelloOpts q;
  q.due_now = 5;
  q.due_device = 9;   // can't be more than due_now
  bad.server = serverWith(q);
  timerWake(bad);
  CHECK(bad.state.due_now == 5 && bad.state.due_app == 0);
}

TEST(server_settings_are_clamped_before_they_set_the_timer) {
  FakeHal h;
  linked(h);
  HelloOpts o;
  o.settings = "{\"wake_every_min\":1,\"utc_offset_min\":0}";
  h.server = serverWith(o);
  timerWake(h);
  CHECK(h.sleep_timer >= (int64_t)(30 * MIN));
}

// ------------------------------------------------------------------ firmware updates
TEST(an_offered_update_installs_at_sleep_with_enough_charge) {
  FakeHal h;
  linked(h);
  HelloOpts o;
  o.firmware = "9.9.9";
  h.server = serverWith(o);
  timerWake(h);
  CHECK(h.ota_calls.size() == 1);
  if (!h.ota_calls.empty()) {
    CHECK(h.ota_calls[0].url == "https://deck.example/api/device/firmware/9.9.9");
    CHECK(h.ota_calls[0].bearer == "tok");
    CHECK(h.ota_calls[0].size == 1200000);
    CHECK(h.ota_calls[0].sha == SHA);
  }
  CHECK(h.restarted && !h.slept);
}

TEST(an_update_waits_for_charge_or_usb) {
  FakeHal h;
  linked(h);
  h.pwr.pct = 30;
  HelloOpts o;
  o.firmware = "9.9.9";
  h.server = serverWith(o);
  timerWake(h);
  CHECK(h.ota_calls.empty());
  CHECK(h.slept && !h.restarted);
  CHECK(h.logged("waits for more charge"));

  h.pwr.usb = true;   // on USB the same battery is fine
  h.calls.clear();
  timerWake(h);
  CHECK(h.ota_calls.size() == 1);
}

TEST(the_running_version_or_a_malformed_offer_is_not_installed) {
  FakeHal h;
  linked(h);
  HelloOpts o;
  o.firmware = reka::FW_VERSION;
  h.server = serverWith(o);
  timerWake(h);
  CHECK(h.ota_calls.empty());

  FakeHal m;
  linked(m);
  m.server = [](const std::string&, const std::string& url, const std::string&) {
    HttpResult r;
    r.status = 200;
    if (url.find("/hello") != std::string::npos)   // a short hash and an absolute URL: both refused
      r.body = "{\"server_ms\":34560000000,\"due_now\":1,\"firmware\":{\"version\":\"9.9.9\",\"url\":\"http://evil/x\","
               "\"size\":10,\"sha256\":\"abc\"},\"settings\":{}}";
    return r;
  };
  timerWake(m);
  CHECK(m.ota_calls.empty());
}

TEST(a_failed_update_is_not_retried_for_a_day) {
  FakeHal h;
  linked(h);
  h.ota_ok = false;
  HelloOpts o;
  o.firmware = "9.9.9";
  h.server = serverWith(o);
  timerWake(h);
  CHECK(h.ota_calls.size() == 1);
  CHECK(h.slept && !h.restarted);   // the old firmware carries on
  CHECK(h.logged("firmware update failed"));
  h.rtc_ms += 4 * HOUR;
  timerWake(h);
  CHECK(h.ota_calls.size() == 1);   // not again yet
  h.rtc_ms += 21 * HOUR;
  h.ota_ok = true;
  timerWake(h);
  CHECK(h.ota_calls.size() == 2);
  CHECK(h.restarted);
}

// ------------------------------------------------------------------ downloads
TEST(a_batch_bigger_than_the_flash_is_trimmed_to_fit) {
  FakeHal h;
  linked(h);
  h.fs_bytes = 440 * 1024;
  HelloOpts o;
  o.stale = true;
  std::string manifest = "{\"batch_id\":\"b1\",\"version\":1,\"assets\":[],\"cards\":[";
  for (int i = 0; i < 100; i++)
    manifest += std::string(i ? "," : "") + "{\"id\":\"c" + std::to_string(i) +
                "\",\"rev\":1,\"kind\":\"basic\",\"crc\":1,\"size\":8000,\"due_ms\":0,\"hide\":[],\"qstrip\":\"\"}";
  manifest += "]}";
  auto hello = serverWith(o);
  h.server = [&](const std::string& m, const std::string& url, const std::string& b) {
    if (url.find("/batch") != std::string::npos) return HttpResult{200, manifest};
    return hello(m, url, b);
  };
  timerWake(h);
  // 440 KB less the 160 KB reserve, half of it for this batch: 140 KB, less 12 KB for a manifest this long and 4 KB
  // for the done list, at 8 KB per card
  CHECK(h.logged("flash holds 15 of 100 cards"));
  CHECK(h.count("/frame/") <= 15);
}

// ------------------------------------------------------------------ running out of cards
// A server for whole review sessions: batches of basic cards with real frames, every review accepted, and the
// hello's answers set by the test. A batch hands the device the latest cards, so the hello after it isn't stale.
struct DeckServer {
  HelloOpts hello;
  bool stale = true;                               // the next hello's answer: there are new cards to fetch
  std::vector<std::vector<std::string>> batches;   // card ids, one batch per /batch call, the last one repeating
  size_t issued = 0;
  bool frames_fail = false;
  uint32_t frame_ms = 0;                           // how long each frame takes to come down
  int hellos = 0;
  std::string frame_z;
  uint32_t frame_crc = 0;

  DeckServer() {   // one frame for every card: a zlib stream of a single stored block (the core only inflates)
    std::vector<uint8_t> fb(reka::FB_BYTES, 0);
    fb[1000] = 0xFF;
    frame_crc = 0xFFFFFFFFu;   // CRC-32, bit by bit (gfx.cpp's crc32 is renamed by a miniz macro, can't link to it)
    for (uint8_t c : fb) {
      frame_crc ^= c;
      for (int k = 0; k < 8; k++) frame_crc = (frame_crc & 1) ? 0xEDB88320u ^ (frame_crc >> 1) : frame_crc >> 1;
    }
    frame_crc ^= 0xFFFFFFFFu;
    uint32_t a = 1, b = 0;
    for (uint8_t c : fb) { a = (a + c) % 65521; b = (b + a) % 65521; }
    uint16_t len = (uint16_t)fb.size(), nlen = (uint16_t)~len;
    frame_z = {'\x78', '\x01', '\x01', (char)(len & 0xFF), (char)(len >> 8), (char)(nlen & 0xFF), (char)(nlen >> 8)};
    frame_z.append((const char*)fb.data(), fb.size());
    uint32_t adler = (b << 16) | a;
    for (int s = 24; s >= 0; s -= 8) frame_z += (char)((adler >> s) & 0xFF);
  }

  HttpResult answer(const std::string& url, const std::string& body) {
    if (url.find("/hello") != std::string::npos) {
      hellos++;
      HelloOpts o = hello;
      o.stale = stale;
      return {200, helloJson(o)};
    }
    if (url.find("/reviews") != std::string::npos) {
      JsonDocument req, resp;
      deserializeJson(req, body);
      JsonArray acc = resp["accepted"].to<JsonArray>();
      for (JsonObject r : req["reviews"].as<JsonArray>()) acc.add(r["rid"].as<uint32_t>());
      std::string out;
      serializeJson(resp, out);
      return {200, out};
    }
    if (url.find("/batch") != std::string::npos) {
      auto& ids = batches[std::min(issued, batches.size() - 1)];
      std::string m = "{\"batch_id\":\"b" + std::to_string(++issued) + "\",\"version\":1,\"assets\":[],\"cards\":[";
      for (size_t i = 0; i < ids.size(); i++)
        m += std::string(i ? "," : "") + "{\"id\":\"" + ids[i] + "\",\"rev\":1,\"kind\":\"basic\",\"crc\":" +
             std::to_string(frame_crc) + ",\"size\":" + std::to_string(frame_z.size()) +
             ",\"due_ms\":0,\"hide\":[],\"qstrip\":\"\"}";
      stale = false;
      return {200, m + "]}"};
    }
    if (url.find("/frame/") != std::string::npos) return frames_fail ? HttpResult{500, ""} : HttpResult{200, frame_z};
    return {404, ""};
  }
};

struct Session {
  FakeHal h;
  DeckServer srv;
  reka::Device d{h};
  explicit Session(std::vector<std::vector<std::string>> batches) {
    linked(h);
    h.fs_bytes = 8 * 1024 * 1024;   // the fake's frames aren't compressed: 48 KB each, not 3
    srv.batches = std::move(batches);
    h.server = [this](const std::string&, const std::string& url, const std::string& body) {
      if (url.find("/frame/") != std::string::npos) {
        h.now_ms += srv.frame_ms;
        h.rtc_ms += srv.frame_ms;
      }
      return srv.answer(url, body);
    };
  }
  // A key wake with nothing on flash: the first batch comes down, then its first card. Then a moment to look at it:
  // a key already down when a sync ends is ignored until it's let go, like the key that woke it.
  void start() {
    d.setup();
    run(100);
  }
  // Out of deep sleep on a key: a new Device over the same board, as after a real wake (RTC memory and flash stay,
  // millis() starts again from 0)
  std::unique_ptr<reka::Device> woke;
  reka::Device& dev() { return woke ? *woke : d; }
  void keyWake(uint8_t key) {
    h.slept = false;
    h.timer_wake = false;
    h.wake_keys = key;
    h.now_ms = 0;
    woke = std::make_unique<reka::Device>(h);
    woke->setup();
    run(100);
  }
  // The quiet check-in: setup() syncs and sleeps again, no loop()
  void timerWake() {
    h.slept = false;
    h.timer_wake = true;
    h.wake_keys = 0;
    h.now_ms = 0;
    woke = std::make_unique<reka::Device>(h);
    woke->setup();
  }
  std::string activeFile(const std::string& name) const {
    auto it = h.settings.find("slot");
    return (it != h.settings.end() && it->second == "1" ? "/s1/" : "/s0/") + name;
  }
  void run(uint32_t ms) {       // loop() passes 10 ms apart
    for (uint32_t t = 0; t < ms; t += 10) {
      h.now_ms += 10;
      h.rtc_ms += 10;
      dev().loop();
    }
  }
  void tap(uint8_t key) {
    h.held = key;
    run(60);
    h.held = 0;
    run(60);
  }
  void good() { tap(0x04); tap(0x04); }   // key 3 shows the answer, key 3 again grades it Good
  size_t mark() const { return h.screens.size(); }
  std::vector<std::string> since(size_t m) const { return {h.screens.begin() + m, h.screens.end()}; }
};

static bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
static size_t at(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) - v.begin(); }

TEST(running_out_while_more_cards_download_never_says_caught_up) {
  Session s({{"a1", "a2", "a3"}, {"b1", "b2", "b3"}});
  s.start();
  CHECK(s.h.screens.back() == "first card");
  s.good();
  s.good();                    // straight after the wake's check-in: too soon to ask again
  CHECK(s.srv.hellos == 1);
  s.srv.stale = true;          // new cards came up meanwhile
  s.srv.frame_ms = 6000;       // and take longer to download than a sync used to wait: 18 s for the three
  size_t m = s.mark();
  s.good();                    // the last card
  auto seen = s.since(m);
  if (std::getenv("SHOW_SCREENS"))
    for (auto& w : seen) std::printf("    screen: %s\n", w.c_str());
  CHECK(has(seen, "looking for more cards"));                  // off the answered card at once
  CHECK(has(seen, "getting more cards"));
  CHECK(at(seen, "looking for more cards") < at(seen, "getting more cards"));
  s.run(1000);
  seen = s.since(m);
  if (std::getenv("SHOW_SCREENS"))
    for (auto& w : seen) std::printf("    screen after: %s\n", w.c_str());
  CHECK(!has(seen, "all done") && !has(seen, "none ready"));
  CHECK(seen.back() == "first card");                          // b1, as soon as the batch landed
  CHECK(s.srv.issued == 2);
}

TEST(running_out_with_nothing_new_says_caught_up) {
  Session s({{"a1", "a2"}});
  s.srv.hello.due_now = 0;
  s.srv.hello.due_device = 0;
  s.start();
  s.good();
  size_t m = s.mark();
  s.good();
  auto seen = s.since(m);
  CHECK(has(seen, "looking for more cards"));
  CHECK(!seen.empty() && seen.back() == "all done");
  CHECK(!has(seen, "getting more cards"));
  CHECK(s.srv.issued == 1);
}

TEST(cards_due_without_questions_are_not_called_caught_up) {
  Session s({{"a1"}});
  s.srv.hello.due_now = 5;
  s.srv.hello.due_device = 5;   // due here, none of them on the device: no question to show yet
  s.start();
  size_t m = s.mark();
  s.good();
  auto seen = s.since(m);
  CHECK(!seen.empty() && seen.back() == "none ready");
  CHECK(!has(seen, "all done"));
}

TEST(a_short_queue_fetches_more_before_it_runs_out) {
  Session s({{"a1", "a2", "a3"}, {"b1", "b2", "b3"}});
  s.start();
  s.run(31000);                 // reading the first card for a while
  s.srv.stale = true;
  s.good();                     // two left: check in behind the next card
  s.run(2000);
  CHECK(s.srv.hellos == 2);
  CHECK(s.srv.issued == 2);     // and the new batch came down in the background
  size_t m = s.mark();
  s.good();
  auto seen = s.since(m);
  CHECK(!has(seen, "looking for more cards") && !has(seen, "all done"));
  CHECK(!seen.empty() && seen.back() == "next card");
}

TEST(a_download_that_breaks_off_says_so) {
  Session s({{"a1"}, {"b1", "b2"}});
  s.start();
  s.srv.stale = true;
  s.srv.frames_fail = true;
  size_t m = s.mark();
  s.good();
  s.run(500);
  auto seen = s.since(m);
  CHECK(has(seen, "getting more cards"));
  CHECK(!seen.empty() && seen.back() == "download failed");
  CHECK(!has(seen, "all done"));
  s.srv.frames_fail = false;
  s.srv.stale = true;
  m = s.mark();
  s.tap(0x01);                  // Sync on the done screen tries again
  s.run(500);
  seen = s.since(m);
  CHECK(!seen.empty() && seen.back() == "first card");
}

static int timesLogged(const FakeHal& h, const std::string& part) {
  int n = 0;
  for (auto& l : h.logs) n += l.find(part) != std::string::npos;
  return n;
}

// A sync has a time limit (20 s at sleep, 60 s on a timer wake), and a batch can take longer than that to come down.
// Starting over at every wake fetched the same first cards again and again, the batch never landed, and the cards on
// the device ran out (prod 2026-11-26/27: 14 syncs in a row, each one the same twenty frames, none committed).
TEST(a_download_cut_short_carries_on_at_the_next_wake) {
  std::vector<std::string> big;
  for (int i = 0; i < 10; i++) big.push_back("b" + std::to_string(i));
  Session s({{"a1", "a2", "a3"}, big});
  s.start();
  CHECK(timesLogged(s.h, "new batch ready") == 1);
  s.srv.stale = true;
  s.srv.frame_ms = 10000;          // 10 s a card: a timer wake has time for about half the batch
  s.timerWake();
  int first = s.h.count("/frame/b");
  CHECK(first > 0 && first < 10);
  CHECK(timesLogged(s.h, "new batch ready") == 1);
  CHECK(s.h.slept);
  s.srv.stale = true;              // the device still reports the old batch, so the server sends this one again
  s.timerWake();
  CHECK(timesLogged(s.h, "files already here") == 1);
  CHECK(s.h.count("/frame/b") == 10);   // only the rest came down
  for (auto& id : big) CHECK(s.h.count("/frame/" + id + "?") == 1);
  CHECK(timesLogged(s.h, "new batch ready") == 2);
  CHECK(s.h.files.count(s.activeFile("c_b9.z")) == 1);
  CHECK(s.h.files[s.activeFile("manifest.json")].find("\"b0\"") != std::string::npos);
  for (auto& f : s.h.files) CHECK(f.first.find("staged.txt") == std::string::npos);   // a whole batch: nothing to resume
  s.keyWake(0x01);
  CHECK(s.h.screens.back() == "first card");
}

TEST(what_the_next_batch_no_longer_lists_is_removed_and_the_rest_reused) {
  std::vector<std::string> big;
  for (int i = 0; i < 10; i++) big.push_back("b" + std::to_string(i));
  Session s({{"a1"}, big, {"b3", "b4", "c1", "c2"}});   // b0-b2 were reviewed on the phone meanwhile
  s.start();
  s.srv.stale = true;
  s.srv.frame_ms = 10000;
  s.timerWake();                   // b0 to b5 come down, then time runs out
  CHECK(s.h.count("/frame/b") == 6);
  s.srv.frame_ms = 0;
  s.srv.stale = true;
  s.timerWake();
  CHECK(s.h.count("/frame/b3?") == 1 && s.h.count("/frame/b4?") == 1);   // from last time
  CHECK(s.h.count("/frame/c1?") == 1 && s.h.count("/frame/c2?") == 1);
  CHECK(timesLogged(s.h, "new batch ready") == 2);
  for (const char* gone : {"c_b0.z", "c_b2.z", "c_b5.z"}) CHECK(s.h.files.count(s.activeFile(gone)) == 0);
  for (const char* kept : {"c_b3.z", "c_b4.z", "c_c1.z", "c_c2.z"}) CHECK(s.h.files.count(s.activeFile(kept)) == 1);
}

TEST(the_batch_a_new_one_replaced_is_emptied_before_the_next_download) {
  Session s({{"a1", "a2"}, {"b1"}, {"c1"}});
  s.start();
  s.srv.stale = true;
  s.timerWake();                   // b1 lands; a1 and a2 stay in the spare half until the next download
  CHECK(timesLogged(s.h, "new batch ready") == 2);
  s.srv.stale = true;
  s.timerWake();
  CHECK(timesLogged(s.h, "new batch ready") == 3);
  CHECK(timesLogged(s.h, "files already here") == 0);
  for (auto& f : s.h.files) CHECK(f.first.find("c_a") == std::string::npos);
  CHECK(s.h.files.count(s.activeFile("c_c1.z")) == 1);
}

TEST(unlinked_while_looking_for_more_cards_shows_the_link_screen) {
  Session s({{"a1"}});
  s.start();
  auto ok = s.h.server;
  s.h.server = [&](const std::string& m, const std::string& url, const std::string& b) {
    if (url.find("/reviews") != std::string::npos) return HttpResult{401, ""};
    return ok(m, url, b);
  };
  size_t n = s.mark();
  s.good();
  auto seen = s.since(n);
  CHECK(!has(seen, "all done") && !has(seen, "none ready"));
  CHECK(s.h.settings["token"].empty());
}

// ------------------------------------------------------------------ the card count
// With DUMP_SCREENS=<dir>, the last picture goes to <dir>/<name>.pbm (1 bit, MSB first, 1 = black: the framebuffer's
// own layout), to look at a layout change without a board. One in greys goes to <name>.pgm instead, a byte a pixel.
static void dumpScreen(const FakeHal& h, const char* name) {
  const char* dir = std::getenv("DUMP_SCREENS");
  if (!dir || h.last_fb.empty()) return;
  bool grey = !h.last_low.empty();
  if (FILE* f = std::fopen((std::string(dir) + "/" + name + (grey ? ".pgm" : ".pbm")).c_str(), "wb")) {
    std::fprintf(f, "P%d\n%d %d\n%s", grey ? 5 : 4, reka::SCREEN_W, reka::SCREEN_H, grey ? "255\n" : "");
    if (!grey) {
      std::fwrite(h.last_fb.data(), 1, h.last_fb.size(), f);
    } else {
      static const uint8_t SHADE[4] = {255, 170, 85, 0};   // white, light, dark, black: high bit, then low bit
      for (int i = 0; i < reka::SCREEN_W * reka::SCREEN_H; i++) {
        int bit = 7 - (i & 7);
        std::fputc(SHADE[((h.last_fb[i >> 3] >> bit) & 1) * 2 + ((h.last_low[i >> 3] >> bit) & 1)], f);
      }
    }
    std::fclose(f);
  }
}

// Ink in a box of the last picture, to tell a drawn count from an empty spot
static int inkIn(const FakeHal& h, int x0, int y0, int x1, int y1) {
  int n = 0;
  for (int y = y0; y < y1; y++)
    for (int x = x0; x < x1; x++) n += (h.last_fb[y * reka::ROW_BYTES + (x >> 3)] >> (7 - (x & 7))) & 1;
  return n;
}

TEST(the_top_row_shows_the_cards_ready_on_the_device) {
  // "N ready" after the date, on every screen with the status row (the date here ends before x 195)
  Session s({{"a1", "a2", "a3"}});
  s.srv.hello.due_now = 67;
  s.srv.hello.due_device = 67;    // the account's count; only three of them are on the device
  s.start();
  dumpScreen(s.h, "review_3_ready");
  int three = inkIn(s.h, 195, 0, 540, 40);
  CHECK(three > 0);
  s.good();
  dumpScreen(s.h, "review_2_ready");
  int two = inkIn(s.h, 195, 0, 540, 40);
  CHECK(two > 0 && two != three);
  s.good();
  s.good();                        // the last one: the done screen
  dumpScreen(s.h, "done_0_ready");
  CHECK(inkIn(s.h, 195, 0, 540, 40) > 0);
  s.run(125000);                   // left alone: the sleep screen, under the account's big count
  CHECK(s.h.screens.back().rfind("sleep screen", 0) == 0);
  dumpScreen(s.h, "sleep_0_ready");
  CHECK(inkIn(s.h, 195, 0, 540, 40) > 0);
}

TEST(a_key_wake_with_cards_on_the_device_reviews_without_syncing) {
  // The 0.3.4 bug: every key wake checked in after the first card, on a Syncing screen the server's new batch kept up
  // for seconds, and again after every 10 reviews. Now a session runs from the cards on flash, and its reviews go up
  // once, on the way back to sleep.
  std::vector<std::string> ids;
  for (int i = 0; i < 20; i++) ids.push_back("c" + std::to_string(i));
  Session s({ids, ids});
  s.start();                                  // the first batch, then left alone: asleep
  s.run(125000);
  CHECK(s.h.slept);
  int hellos = s.srv.hellos, joins = s.h.wifi_joins;
  size_t m0 = s.mark();
  s.keyWake(0x02);
  if (std::getenv("SHOW_SCREENS")) for (auto& w : s.since(m0)) std::printf("    screen: %s\n", w.c_str());
  CHECK(s.h.screens.back() == "first card");
  CHECK(s.srv.hellos == hellos);              // no check-in to start the session
  size_t m = s.mark();
  for (int i = 0; i < 12; i++) s.good();      // past the old every-10 check-in, short of running low
  CHECK(s.srv.hellos == hellos);
  CHECK(!has(s.since(m), "syncing"));
  CHECK(s.h.wifi_joins == joins);             // the radio stayed off the whole session
  s.run(125000);                              // put down: the reviews upload on the way to sleep
  CHECK(s.h.slept);
  CHECK(s.srv.hellos == hellos + 1);
  CHECK(s.h.logged("uploaded 12 reviews"));
}

TEST(a_check_in_for_more_cards_gets_its_own_screen_between_cards) {
  std::vector<std::string> ids;
  for (int i = 0; i < 14; i++) ids.push_back("c" + std::to_string(i));
  Session s({ids});
  s.start();
  s.run(31000);                               // long enough since the wake's check-in to ask again
  int hellos = s.srv.hellos;
  for (int i = 0; i < 11; i++) s.good();      // three left
  CHECK(s.srv.hellos == hellos);
  // Someone presses key 3 at the Syncing screen to see whether it's alive: that mustn't reveal the next card
  auto inner = s.h.server;
  std::vector<uint8_t> sync_screen;
  s.h.server = [&](const std::string& m, const std::string& url, const std::string& b) {
    if (url.find("/hello") != std::string::npos) {
      s.h.pressed |= 0x04;
      sync_screen = s.h.last_fb;
    }
    return inner(m, url, b);
  };
  size_t m = s.mark();
  s.good();                                   // down to the last two: the check-in, between cards
  s.run(300);
  auto seen = s.since(m);
  CHECK(s.srv.hellos == hellos + 1);
  CHECK(has(seen, "syncing") && at(seen, "syncing") < at(seen, "next card"));
  CHECK(!seen.empty() && seen.back() == "next card");   // the press at the Syncing screen was dropped
  s.h.last_fb = sync_screen;
  dumpScreen(s.h, "syncing");
}

// ------------------------------------------------------------------ updates from the info page
static void openInfo(Session& s) {
  s.h.held = 0x09;   // the menu chord
  s.run(2100);
  s.h.held = 0;
  s.run(100);
  s.tap(0x02);       // down to "Sync now"
  s.tap(0x02);       // down to "Info and updates"
  s.tap(0x04);       // select
}

TEST(with_auto_update_off_an_offer_waits_for_the_info_page) {
  Session s({{"a1", "a2"}});
  s.h.settings["autoupd"] = "0";
  s.srv.hello.firmware = "9.9.9";
  s.start();
  CHECK(s.h.logged("9.9.9 is available, auto-update is off"));
  s.run(125000);                          // left alone: goes to sleep
  CHECK(s.h.slept && s.h.ota_calls.empty());
}

TEST(the_info_page_checks_for_an_update_and_installs_it) {
  Session s({{"a1", "a2"}});
  s.start();
  openInfo(s);
  CHECK(s.h.screens.back() == "device info");
  int hellos = s.srv.hellos;
  s.srv.hello.firmware = "9.9.9";         // released since the wake's check-in
  s.tap(0x01);                            // Check
  CHECK(s.srv.hellos == hellos + 1);
  CHECK(s.h.ota_calls.empty());           // a check only looks
  s.tap(0x02);                            // auto-update off, remembered
  CHECK(s.h.settings["autoupd"] == "0");
  s.tap(0x01);                            // Install
  CHECK(s.h.ota_calls.size() == 1 && s.h.restarted);
}

TEST(a_failed_install_from_the_info_page_can_be_retried_at_once) {
  Session s({{"a1"}});
  s.h.ota_ok = false;
  s.srv.hello.firmware = "9.9.9";
  s.start();
  openInfo(s);
  s.tap(0x01);                            // Install: fails
  CHECK(s.h.ota_calls.size() == 1 && !s.h.restarted);
  CHECK(s.h.screens.back() == "device info");
  s.h.ota_ok = true;
  s.tap(0x01);                            // Check finds it again...
  s.tap(0x01);                            // ...and Install doesn't wait a day
  CHECK(s.h.ota_calls.size() == 2 && s.h.restarted);
}

TEST(no_battery_reading_on_a_computer_still_updates_at_sleep) {
  // The gauge runs off the cell: a dead or missing one silences it, and the board runs off USB
  Session s({{"a1"}});
  s.h.pwr.gauge = false;
  s.h.pwr.usb_host = true;
  s.srv.hello.firmware = "9.9.9";
  s.start();
  s.run(125000);
  CHECK(s.h.ota_calls.size() == 1 && s.h.restarted);
  CHECK(s.h.calls.size() && s.h.calls[0].body.find("\"battery\"") == std::string::npos);   // no made-up 100%

  Session w({{"a1"}});                    // on a wall charger: nothing says it's powered, so it waits
  w.h.pwr.gauge = false;
  w.srv.hello.firmware = "9.9.9";
  w.start();
  w.run(125000);
  CHECK(w.h.ota_calls.empty() && w.h.slept);
  CHECK(w.h.logged("waits for a battery reading or USB"));
}

// ------------------------------------------------------------------ picture cards
// CRC-32 bit by bit (gfx.cpp's is renamed by a miniz macro), and a zlib stream of stored blocks (the core only inflates)
static uint32_t crcOf(const std::vector<uint8_t>& d) {
  uint32_t c = 0xFFFFFFFFu;
  for (uint8_t v : d) {
    c ^= v;
    for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
  }
  return c ^ 0xFFFFFFFFu;
}
static std::string zstore(const std::vector<uint8_t>& d) {
  std::string z = "\x78\x01";
  for (size_t at = 0; at < d.size();) {
    size_t n = std::min<size_t>(65535, d.size() - at);
    uint16_t len = (uint16_t)n, inv = (uint16_t)~len;
    z += (char)(at + n == d.size());
    z += {(char)(len & 0xFF), (char)(len >> 8), (char)(inv & 0xFF), (char)(inv >> 8)};
    z.append((const char*)d.data() + at, n);
    at += n;
  }
  uint32_t a = 1, b = 0;
  for (uint8_t c : d) { a = (a + c) % 65521; b = (b + a) % 65521; }
  uint32_t adler = (b << 16) | a;
  for (int s = 24; s >= 0; s -= 8) z += (char)((adler >> s) & 0xFF);
  return z;
}

// A server of picture cards. Card "a" and card "b" share picture "shared" at (400, 60); "t" is a text card.
struct PicServer {
  std::map<std::string, std::vector<uint8_t>> pics, frames;
  std::map<std::string, std::string> pic_json, card_json;   // by name, by card id
  std::vector<std::string> order;                           // cards of the batch
  HelloOpts hello;
  bool stale = true;
  int issued = 0;
  // The lock screen: no block until a test sets a layout, then this layout with the picture lock_offer (by name)
  std::string lock_layout, lock_change = "sleep", lock_show = "{\"due\":true,\"date\":true,\"battery\":true,\"sync\":true}";
  std::string lock_offer;
  std::map<std::string, std::vector<uint8_t>> locks;
  std::map<std::string, std::string> lock_json;
  bool lock_fails = false;

  void lock(const std::string& name, int w, int bpp, std::vector<uint8_t> bits, uint32_t crc = 0) {
    locks[name] = bits;
    lock_json[name] = "{\"name\":\"" + name + "\",\"crc\":" + std::to_string(crc ? crc : crcOf(bits)) + ",\"size\":" +
                      std::to_string(zstore(bits).size()) + ",\"w\":" + std::to_string(w) + ",\"h\":480,\"bpp\":" +
                      std::to_string(bpp) + "}";
  }
  void pic(const std::string& name, int w, int h, int bpp, std::vector<uint8_t> bits) {
    pics[name] = bits;
    pic_json[name] = "{\"name\":\"" + name + "\",\"crc\":" + std::to_string(crcOf(bits)) + ",\"size\":" +
                     std::to_string(zstore(bits).size() > 60000 ? 12000 : 3000) + ",\"w\":" + std::to_string(w) +
                     ",\"h\":" + std::to_string(h) + ",\"bpp\":" + std::to_string(bpp) + "}";
  }
  void card(const std::string& id, std::vector<uint8_t> frame, const std::string& extra, const std::string& kind = "basic") {
    frames[id] = frame;
    card_json[id] = "{\"id\":\"" + id + "\",\"rev\":1,\"kind\":\"" + kind + "\",\"crc\":" + std::to_string(crcOf(frame)) +
                    ",\"size\":3000,\"due_ms\":0,\"hide\":[],\"qstrip\":\"\"" + extra + "}";
    order.push_back(id);
  }
  HttpResult answer(const std::string& url, const std::string& body) {
    if (url.find("/hello") != std::string::npos) {
      HelloOpts o = hello;
      o.stale = stale;
      if (!lock_layout.empty())
        o.lock = "{\"layout\":\"" + lock_layout + "\",\"change\":\"" + lock_change + "\",\"show\":" + lock_show +
                 ",\"pic\":" + (lock_offer.empty() ? std::string("null") : lock_json[lock_offer]) + "}";
      return {200, helloJson(o)};
    }
    if (url.find("/reviews") != std::string::npos) {
      JsonDocument req, resp;
      deserializeJson(req, body);
      JsonArray acc = resp["accepted"].to<JsonArray>();
      for (JsonObject r : req["reviews"].as<JsonArray>()) acc.add(r["rid"].as<uint32_t>());
      std::string out;
      serializeJson(resp, out);
      return {200, out};
    }
    if (url.find("/batch") != std::string::npos) {
      std::string m = "{\"batch_id\":\"b" + std::to_string(++issued) + "\",\"version\":1,\"assets\":[],\"pics\":[", sep;
      for (auto& p : pic_json) m += sep + p.second, sep = ",";
      m += "],\"cards\":[";
      sep.clear();
      for (auto& id : order) m += sep + card_json[id], sep = ",";
      stale = false;
      return {200, m + "]}"};
    }
    if (url.find("/lock/") != std::string::npos) {
      auto it = locks.find(url.substr(url.find("/lock/") + 6));
      return lock_fails ? HttpResult{500, ""} : it == locks.end() ? HttpResult{404, ""} : HttpResult{200, zstore(it->second)};
    }
    auto tail = [&](const char* key) { size_t i = url.find(key) + std::string(key).size(); return url.substr(i, url.find('?', i) - i); };
    if (url.find("/pic/") != std::string::npos) {
      auto it = pics.find(tail("/pic/"));
      return it == pics.end() ? HttpResult{404, ""} : HttpResult{200, zstore(it->second)};
    }
    if (url.find("/frame/") != std::string::npos) return {200, zstore(frames[tail("/frame/")])};
    return {404, ""};
  }
};

struct PicSession : Session {
  PicServer pic;
  PicSession() : Session({{}}) {
    h.server = [this](const std::string&, const std::string& url, const std::string& body) { return pic.answer(url, body); };
  }
  bool ink(int x, int y) const { return h.last_fb[y * 100 + x / 8] & (0x80 >> (x & 7)); }
  bool low(int x, int y) const { return h.last_low[y * 100 + x / 8] & (0x80 >> (x & 7)); }
  reka::Refresh lastMode() const { return h.modes.back(); }
  void hold(uint8_t key, uint32_t ms) { h.held = key; run(ms); h.held = 0; run(60); }
};

static std::vector<uint8_t> frameWith(int x, int y, int w, int h) {
  std::vector<uint8_t> f(reka::FB_BYTES, 0);
  for (int yy = y; yy < y + h; yy++)
    for (int xx = x; xx < x + w; xx++) f[yy * 100 + xx / 8] |= 0x80 >> (xx & 7);
  return f;
}
static std::vector<uint8_t> solid(int w, int h, uint8_t v = 0xFF) { return std::vector<uint8_t>((size_t)((w + 7) / 8) * h, v); }
static const std::string SHARED = ",\"pic\":{\"name\":\"shared\",\"x\":400,\"y\":60}";

TEST(a_picture_is_drawn_into_its_card_with_masks_on_the_question_only) {
  PicSession s;
  s.pic.pic("shared", 160, 80, 1, solid(160, 80));
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED + ",\"masks\":[[40,296,200,40,0],[420,70,40,20,2]]");
  s.start();
  CHECK(s.ink(405, 65));          // the picture
  CHECK(!s.ink(50, 305));         // the answer is covered
  CHECK(s.ink(421, 72));          // the box's outline...
  CHECK(!s.ink(426, 80));         // ...and paper inside it, over the picture
  CHECK(s.ink(470, 80));
  s.tap(0x01);
  CHECK(s.ink(50, 305));          // the answer, and the label that was covered
  CHECK(s.ink(426, 80));
  CHECK(s.ink(405, 65));
}

TEST(a_patch_swaps_the_question_for_the_answer) {
  PicSession s;
  std::vector<uint8_t> f = frameWith(48, 100, 8, 8);      // the answer's pixels
  std::vector<uint8_t> patch(2 * 16, 0);                  // 16 x 16 at (48, 100): the question's
  patch[0] = 0x00, patch[1] = 0xFF;
  f.insert(f.end(), patch.begin(), patch.end());
  s.pic.card("a", f, ",\"patch\":[48,100,16,16]");
  s.start();
  CHECK(!s.ink(50, 100));
  CHECK(s.ink(58, 100));
  s.tap(0x01);
  CHECK(s.ink(50, 100));
  CHECK(!s.ink(58, 100));
}

TEST(one_picture_on_two_cards_downloads_once_and_survives_the_next_batch) {
  PicSession s;
  s.pic.pic("shared", 160, 80, 1, solid(160, 80));
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED);
  s.pic.card("b", frameWith(48, 340, 40, 10), SHARED);
  s.pic.card("t", frameWith(48, 380, 40, 10), "");
  s.start();
  CHECK(s.h.count("/pic/shared") == 1);
  CHECK(s.h.count("/frame/") == 3);
  s.good();
  CHECK(s.ink(405, 65));          // the second card shows it too
  s.pic.stale = true;
  s.h.now_ms += 31000, s.h.rtc_ms += 31000;   // past the gap it leaves between check-ins
  s.good();                       // two cards left or fewer: it checks in and fetches the next batch
  s.run(500);
  CHECK(s.pic.issued == 2);
  CHECK(s.h.count("/pic/shared") == 1);   // copied across on flash
}

TEST(holding_a_middle_key_shows_the_bigger_picture_and_any_key_goes_back) {
  PicSession s;
  s.pic.pic("shared", 160, 80, 1, solid(160, 80));
  s.pic.pic("big", 640, 400, 1, solid(640, 400));
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED + ",\"masks\":[[40,296,200,40,0]],\"zoom\":{\"name\":\"big\",\"x\":80,\"y\":40,\"masks\":[[200,200,60,40,2]]}");
  s.pic.card("t", frameWith(48, 380, 40, 10), ",\"masks\":[[40,376,200,20,0]]");
  s.start();
  CHECK(!s.ink(90, 300));
  s.hold(0x02, 900);
  CHECK(s.h.screens.back() == "bigger picture");
  CHECK(s.ink(90, 300));
  CHECK(!s.ink(210, 210));        // still covered: this is the question
  s.tap(0x04);                    // goes back, and doesn't show the answer
  CHECK(s.h.screens.back() == "back from the picture");
  CHECK(!s.ink(90, 300));
  size_t m = s.mark();
  s.tap(0x02);                    // a short press on the same key still shows the answer
  CHECK(s.since(m) == std::vector<std::string>{"reveal answer"});
  s.hold(0x04, 900);              // key 3 too, and on the answer nothing is covered
  CHECK(s.ink(210, 210));
  s.tap(0x01);
  m = s.mark();
  s.tap(0x04);
  CHECK(s.since(m) == std::vector<std::string>{"next card"});   // graded Good, on to the next
  s.h.held = 0x02;                // a text card has no bigger picture: key 2 acts as it goes down
  s.run(40);
  CHECK(s.h.screens.back() == "reveal answer");
  s.h.held = 0;
}

TEST(greys_go_up_with_a_grey_refresh_and_stay_while_the_card_is_up) {
  PicSession s;
  s.h.settings["greys"] = "1";
  std::vector<uint8_t> two = solid(160, 80, 0x00);                // high plane clear, low plane set: light grey
  auto low = solid(160, 80);
  two.insert(two.end(), low.begin(), low.end());
  s.pic.pic("shared", 160, 80, 2, two);
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED + ",\"masks\":[[40,296,200,40,0],[420,70,40,20,2]]");
  s.pic.card("t", frameWith(48, 380, 40, 10), "");
  s.start();
  CHECK(s.lastMode() == reka::Refresh::Grey);
  CHECK(!s.ink(405, 65) && s.low(405, 65));                       // light grey
  CHECK(!s.ink(435, 80) && !s.low(435, 80));                      // paper inside the box
  CHECK(s.ink(421, 72) && s.low(421, 72));                        // its outline is black
  s.tap(0x01);
  CHECK(s.lastMode() == reka::Refresh::Window);                   // the greys stay put
  s.hold(0x01, 1200);                                             // a note over the card (nothing to undo)
  CHECK(s.lastMode() == reka::Refresh::Window);
  s.run(3000);                                                    // and cleared again
  CHECK(s.lastMode() == reka::Refresh::Window);
  s.tap(0x04);
  CHECK(s.lastMode() != reka::Refresh::Partial && s.lastMode() != reka::Refresh::Window);   // greys wiped before the next
}

TEST(a_panel_whose_greys_do_not_survive_a_partial_refresh_redraws_them) {
  PicSession s;
  s.h.settings["greys"] = "2";
  std::vector<uint8_t> two = solid(160, 80, 0x00);
  auto low = solid(160, 80);
  two.insert(two.end(), low.begin(), low.end());
  s.pic.pic("shared", 160, 80, 2, two);
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED + ",\"masks\":[[40,296,200,40,0]]");
  s.start();
  s.tap(0x01);
  CHECK(s.lastMode() == reka::Refresh::Grey);
  CHECK(s.ink(50, 305) && s.low(50, 305) && s.low(405, 65));
}

TEST(a_black_and_white_panel_never_gets_a_grey_refresh) {
  PicSession s;                                                   // greys never checked on this device
  std::vector<uint8_t> two = solid(160, 80);
  two.insert(two.end(), two.begin(), two.end());
  s.pic.pic("shared", 160, 80, 2, two);
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED);
  s.start();
  s.tap(0x01);
  CHECK(std::find(s.h.modes.begin(), s.h.modes.end(), reka::Refresh::Grey) == s.h.modes.end());
  CHECK(s.ink(405, 65));
}

// Picture cards between text ones, with plenty of text after so no refill check-in comes between them
static void pictureDeck(PicSession& s, bool grey = false) {
  if (grey) {
    std::vector<uint8_t> two = solid(160, 80, 0x00);              // light grey
    auto low = solid(160, 80);
    two.insert(two.end(), low.begin(), low.end());
    s.pic.pic("shared", 160, 80, 2, two);
  } else {
    s.pic.pic("shared", 160, 80, 1, solid(160, 80));
  }
  s.pic.card("t", frameWith(48, 380, 40, 10), "");
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED + ",\"masks\":[[40,296,200,40,0],[420,70,40,20,2]]");
  s.pic.card("b", frameWith(48, 340, 40, 10), SHARED + ",\"masks\":[[40,336,200,40,0],[460,90,40,20,2]]");
  for (int i = 0; i < 6; i++) s.pic.card("u" + std::to_string(i), frameWith(48, 380, 40, 10), "");
}
static std::vector<reka::Refresh> modesSince(const PicSession& s, size_t m) { return {s.h.modes.begin() + m, s.h.modes.end()}; }
using R = reka::Refresh;

TEST(a_new_picture_goes_up_with_a_full_refresh_and_stays_through_its_answer) {
  PicSession s;
  pictureDeck(s);
  s.start();
  CHECK(s.h.screens.back() == "first card");
  s.tap(0x04);                                                    // the text card's answer
  size_t m = s.mark();
  s.tap(0x04);                                                    // Good: on to picture card a
  CHECK(s.since(m) == std::vector<std::string>{"next card"});
  CHECK(modesSince(s, m) == std::vector<R>{R::Full});             // what was there before doesn't show through it
  CHECK(s.ink(405, 65));
  m = s.mark();
  s.tap(0x04);                                                    // its answer: same picture, nothing to clean
  CHECK(modesSince(s, m) == std::vector<R>{R::Partial});
  m = s.mark();
  s.tap(0x04);                                                    // card b: the same picture file, other boxes over it
  CHECK(modesSince(s, m) == std::vector<R>{R::Full});
  s.tap(0x04);
  m = s.mark();
  s.tap(0x04);                                                    // a text card turns the page as before
  CHECK(s.since(m) == std::vector<std::string>{"next card"});
  CHECK(modesSince(s, m) == std::vector<R>{R::Partial});
  CHECK(s.h.state.last_full_rtc != 0);                            // a full refresh: counts as the day's deep clean
}

TEST(a_note_over_a_picture_card_does_not_clean_the_panel_again) {
  PicSession s;
  s.pic.pic("shared", 160, 80, 1, solid(160, 80));
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED);
  for (int i = 0; i < 6; i++) s.pic.card("u" + std::to_string(i), frameWith(48, 380, 40, 10), "");
  s.start();                                                      // picture card a first: nothing to undo
  CHECK(s.h.screens.back() == "first card" && s.lastMode() == R::Full);
  size_t m = s.mark();
  s.hold(0x01, 1200);                                             // a note over it...
  s.run(3000);                                                    // ...and put back
  CHECK(s.since(m) == (std::vector<std::string>{"note: Nothing to undo", "note cleared"}));
  CHECK(modesSince(s, m) == (std::vector<R>{R::Partial, R::Partial}));
}

TEST(a_picture_in_greys_gets_a_full_refresh_then_its_greys) {
  for (const char* greys : {"1", "2"}) {
    PicSession s;
    s.h.settings["greys"] = greys;
    pictureDeck(s, true);
    s.start();
    s.tap(0x04);
    size_t m = s.mark();
    s.tap(0x04);                                                  // on to picture card a
    CHECK(s.since(m) == (std::vector<std::string>{"next card, clean for the picture", "next card"}));
    CHECK(modesSince(s, m) == (std::vector<R>{R::Full, R::Grey}));
    CHECK(!s.ink(405, 65) && s.low(405, 65));                     // light grey, after all
    m = s.mark();
    s.tap(0x04);                                                  // its answer: no clean, the greys as before
    CHECK(modesSince(s, m) == std::vector<R>{std::string(greys) == "1" ? R::Window : R::Grey});
  }
}

TEST(pic_clean_picks_the_refresh_a_new_picture_gets) {
  for (int level : {0, 1}) {
    PicSession s;
    s.pic.hello.settings = "{\"wake_every_min\":240,\"utc_offset_min\":0,\"pic_clean\":" + std::to_string(level) + "}";
    pictureDeck(s);
    s.start();
    s.tap(0x04);
    size_t m = s.mark();
    s.tap(0x04);                                                  // on to picture card a
    CHECK(modesSince(s, m) == std::vector<R>{level ? R::Fast : R::Partial});
  }
  PicSession s;                                                   // out of range: clamped to the full refresh
  s.pic.hello.settings = "{\"wake_every_min\":240,\"utc_offset_min\":0,\"pic_clean\":9}";
  pictureDeck(s);
  s.start();
  s.tap(0x04);
  size_t m = s.mark();
  s.tap(0x04);
  CHECK(modesSince(s, m) == std::vector<R>{R::Full});
}

TEST(the_bigger_picture_and_the_way_back_are_new_pictures_too) {
  PicSession s;
  s.pic.pic("shared", 160, 80, 1, solid(160, 80));
  s.pic.pic("big", 640, 400, 1, solid(640, 400));
  s.pic.card("t", frameWith(48, 380, 40, 10), "");
  s.pic.card("a", frameWith(48, 300, 40, 10), SHARED + ",\"masks\":[[40,296,200,40,0]],\"zoom\":{\"name\":\"big\",\"x\":80,\"y\":40,\"masks\":[[200,200,60,40,2]]}");
  for (int i = 0; i < 6; i++) s.pic.card("u" + std::to_string(i), frameWith(48, 380, 40, 10), "");
  s.start();
  s.good();                                                       // on to picture card a
  size_t m = s.mark();
  s.hold(0x02, 900);
  CHECK(s.since(m) == std::vector<std::string>{"bigger picture"});
  CHECK(modesSince(s, m) == std::vector<R>{R::Full});
  m = s.mark();
  s.tap(0x04);                                                    // back: the card's own picture over the big one's ghost
  CHECK(s.since(m) == std::vector<std::string>{"back from the picture"});
  CHECK(modesSince(s, m) == std::vector<R>{R::Full});
  m = s.mark();
  s.tap(0x02);
  CHECK(modesSince(s, m) == std::vector<R>{R::Partial});
}

TEST(a_manifest_that_points_outside_the_screen_or_at_no_picture_is_not_drawn) {
  reka::Manifest m;
  CHECK(m.parse("{\"pics\":[{\"name\":\"ok\",\"w\":160,\"h\":80,\"bpp\":1},{\"name\":\"huge\",\"w\":900,\"h\":80,\"bpp\":1},"
                "{\"name\":\"odd\",\"w\":10,\"h\":10,\"bpp\":7}],\"cards\":["
                "{\"id\":\"a\",\"pic\":{\"name\":\"ok\",\"x\":640,\"y\":400}},"
                "{\"id\":\"b\",\"pic\":{\"name\":\"ok\",\"x\":648,\"y\":0}},"
                "{\"id\":\"c\",\"pic\":{\"name\":\"ok\",\"x\":3,\"y\":0}},"
                "{\"id\":\"d\",\"pic\":{\"name\":\"huge\",\"x\":0,\"y\":0}},"
                "{\"id\":\"e\",\"pic\":{\"name\":\"gone\",\"x\":0,\"y\":0}},"
                "{\"id\":\"f\",\"zoom\":{\"name\":\"gone\",\"x\":0,\"y\":0},\"masks\":[[-5,470,9000,40,0],[900,0,5,5,0],[0,0,-4,3,1]]},"
                "{\"id\":\"g\",\"patch\":[4,0,16,16]}]}"));
  CHECK(m.pics.size() == 1);
  std::string ids;
  for (auto& c : m.cards) ids += c.id;
  CHECK(ids == "af");                                             // the rest can't be shown
  CHECK(m.cards[1].zoom.name.empty());                            // but a card works without its bigger picture
  CHECK(m.cards[1].masks.size() == 1 && m.cards[1].masks[0].x == 0 && m.cards[1].masks[0].w == 800 && m.cards[1].masks[0].h == 10);
}

TEST(a_full_flash_gives_up_bigger_pictures_first) {
  PicSession s;
  s.h.fs_bytes = (160 + 2 * 44) * 1024;                           // room for 44 KB of batch
  s.pic.pic("shared", 160, 80, 1, solid(160, 80));
  for (int i = 0; i < 3; i++) s.pic.pic("big" + std::to_string(i), 800, 430, 2, std::vector<uint8_t>(100 * 430 * 2, 0x55));
  for (int i = 0; i < 3; i++)
    s.pic.card("c" + std::to_string(i), frameWith(48, 300, 40, 10),
               SHARED + ",\"zoom\":{\"name\":\"big" + std::to_string(i) + "\",\"x\":0,\"y\":0}");
  s.start();
  CHECK(s.h.logged("flash holds 3 of 3 cards, 2 of 4 pictures"));   // all the cards, and one bigger picture
  CHECK(s.h.count("/pic/big0") == 1);
  CHECK(s.h.count("/pic/big1") == 0);
  CHECK(s.ink(405, 65));
}

TEST(every_batch_gets_the_same_share_of_the_flash) {
  PicSession s;
  s.h.fs_bytes = 4096 * 1024;
  for (int i = 0; i < 12; i++) {
    s.pic.pic("p" + std::to_string(i), 800, 430, 1, std::vector<uint8_t>(100 * 430, (uint8_t)(i * 17 + 1)));
    s.pic.card("c" + std::to_string(i), frameWith(48, 440, 40, 10), ",\"pic\":{\"name\":\"p" + std::to_string(i) + "\",\"x\":0,\"y\":0}");
  }
  s.start();
  s.pic.stale = true;
  s.hold(0x09, 2300);                                             // menu, Sync now: the next batch, beside the first
  s.tap(0x02);
  s.tap(0x04);
  s.run(500);
  CHECK(s.pic.issued == 2);
  std::vector<std::string> rooms;
  for (auto& c : s.h.calls)
    if (c.url.find("/batch") != std::string::npos) rooms.push_back(c.url.substr(c.url.find("room=")));
  CHECK(rooms.size() == 2 && rooms[0] == rooms[1]);
  CHECK(rooms[0] == "room=" + std::to_string(1968 * 1024));   // half of what's left after the reserve
}

TEST(the_device_says_what_it_can_do_with_pictures) {
  PicSession s;
  s.h.settings["greys"] = "1";
  s.h.settings["tone"] = "3";
  s.pic.card("t", frameWith(48, 380, 40, 10), "");
  s.start();
  std::string batch, hello;
  for (auto& c : s.h.calls) {
    if (c.url.find("/batch") != std::string::npos) batch = c.url;
    if (c.url.find("/hello") != std::string::npos && hello.empty()) hello = c.body;
  }
  CHECK(batch.find("&pics=1&greys=1&tone=3&room=") != std::string::npos);
  CHECK(hello.find("\"pics\":1") != std::string::npos && hello.find("\"greys\":1") != std::string::npos && hello.find("\"tone\":3") != std::string::npos);
}

TEST(the_picture_check_remembers_what_the_panel_can_do) {
  PicSession s;
  s.pic.card("t", frameWith(48, 380, 40, 10), "");
  s.start();
  auto open = [&] {
    s.hold(0x09, 2300);                                           // menu
    CHECK(s.h.screens.back() == "menu");
    for (int i = 0; i < 3; i++) s.tap(0x02);                      // Hardware check
    s.tap(0x04);
    s.tap(0x01);                                                  // Pictures
    CHECK(s.h.screens.back() == "grey check");
    CHECK(s.lastMode() == reka::Refresh::Grey);
  };
  open();
  CHECK(!s.ink(100, 150) && !s.low(100, 150));                    // white, light, dark, black
  CHECK(!s.ink(240, 150) && s.low(240, 150));
  CHECK(s.ink(380, 150) && !s.low(380, 150));
  CHECK(s.ink(510, 150) && s.low(510, 150));
  s.tap(0x04);                                                    // yes, four greys
  CHECK(s.lastMode() == reka::Refresh::Window);
  s.tap(0x04);                                                    // yes, they held
  s.tap(0x02);                                                    // shading 2
  CHECK(s.h.settings["greys"] == "1" && s.h.settings["tone"] == "2");
  s.tap(0x01);                                                    // run again
  s.tap(0x08);                                                    // no greys: straight on to the shading
  CHECK(s.h.screens.back() == "shading check");
  s.tap(0x08);
  CHECK(s.h.settings["greys"] == "0" && s.h.settings["tone"] == "4");
  s.tap(0x08);                                                    // done
  CHECK(s.h.screens.back() == "menu");
}

// ------------------------------------------------------------------ lock screen
// A picture to look at in a dump: a sky darkening to the top, a sun, two hills, dithered (4 x 4 Bayer) to four greys
// for bpp 2 or to black and white for bpp 1. seed moves the sun, so two pictures differ.
struct Scene {
  int w, bpp, seed = 0;
  int level(int x, int y) const {   // 0 white to 3 black
    static const int BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    float s = 0.1f + 0.4f * (1 - y / 480.0f);
    float sx = x - (w * 0.62f + seed * 40), sy = y - 150.0f;
    if (sx * sx + sy * sy < 60 * 60) s = 0.0f;
    if (y > 300 + 40 * std::sin(x / 90.0f)) s = 0.55f;
    if (y > 390 + 30 * std::sin(x / 60.0f + 1)) s = 0.9f;
    int steps = bpp == 2 ? 3 : 1;
    int l = std::min(steps, (int)(s * steps + BAYER[y & 3][x & 3] / 16.0f));
    return bpp == 2 ? l : l * 3;
  }
  std::vector<uint8_t> bits() const {
    int stride = (w + 7) / 8;
    std::vector<uint8_t> out((size_t)stride * 480 * bpp, 0);
    for (int y = 0; y < 480; y++)
      for (int x = 0; x < w; x++) {
        int l = level(x, y);
        uint8_t bit = 0x80 >> (x & 7);
        if (l >> 1) out[y * stride + x / 8] |= bit;
        if (bpp == 2 && (l & 1)) out[(size_t)stride * 480 + y * stride + x / 8] |= bit;
      }
    return out;
  }
};

struct LockSession : PicSession {
  explicit LockSession(const std::string& layout, int greys = 1) {
    h.settings["greys"] = std::to_string(greys);
    for (int i = 0; i < 6; i++) pic.card("t" + std::to_string(i), frameWith(48, 380, 40, 10), "");
    pic.lock_layout = layout;
  }
  int picW() const { return pic.lock_layout == "side" ? 520 : 800; }
  Scene offer(const std::string& name, int bpp = 2, uint32_t crc = 0) {
    Scene sc{picW(), bpp, (int)pic.locks.size()};
    pic.lock(name, sc.w, bpp, sc.bits(), crc);
    pic.lock_offer = name;
    return sc;
  }
  void sleep() { run(125000); }
  // A session someone sees: a key wake, one card graded (so the way back to sleep checks in), then left alone
  void session() {
    keyWake(0x04);
    good();
    sleep();
  }
  int level(int x, int y) const {   // what the panel shows, 0 white to 3 black
    bool hi = ink(x, y);
    return h.last_low.empty() ? (hi ? 3 : 0) : hi * 2 + low(x, y);
  }
  std::string onFlash() const {     // the lock file's entry, "" for none
    auto it = h.files.find("/lock.z");
    return it == h.files.end() ? "" : it->second.substr(0, it->second.find('\n'));
  }
  std::string lastHello() const {
    for (size_t i = h.calls.size(); i-- > 0;)
      if (h.calls[i].url.find("/hello") != std::string::npos) return h.calls[i].body;
    return "";
  }
};

TEST(a_hello_says_what_the_flash_holds_and_reads_the_lock_screen) {
  FakeHal h;
  linked(h);
  h.connected = true;
  reka::Api api(h);
  api.configure("https://deck.example", "tok");
  HelloOpts o;
  auto ask = [&](const std::string& lock, reka::Hello& out) {
    o.lock = lock;
    h.server = serverWith(o);
    reka::FlashInfo f;
    f.total = 1048576, f.free = 413696, f.lock_shown = "3beb9412";
    return api.hello("b1", 1, 3, 0, reka::Pictures{}, f, out) == reka::Net::Ok;
  };
  reka::Hello out;
  CHECK(ask("{\"layout\":\"badge\",\"change\":\"day\",\"show\":{\"due\":false,\"battery\":true},"
            "\"pic\":{\"name\":\"573e7c46\",\"crc\":77,\"size\":53112,\"w\":800,\"h\":480,\"bpp\":2}}", out));
  std::string body = h.calls.back().body;
  CHECK(body.find("\"fs_total\":1048576") != std::string::npos && body.find("\"fs_free\":413696") != std::string::npos);
  CHECK(body.find("\"lock_cap\":1") != std::string::npos && body.find("\"lock_shown\":\"3beb9412\"") != std::string::npos);
  CHECK(out.has_lock && out.lock.layout == "badge" && out.lock.change == "day");
  CHECK(!out.lock.due && out.lock.battery && out.lock.date && !out.lock.sync);   // what isn't said stays as it was
  CHECK(out.lock_pic.name == "573e7c46" && out.lock_pic.crc == 77 && out.lock_pic.size == 53112 && out.lock_pic.bpp == 2);
  // a picture the wrong size for its layout, a name that isn't plain, a layout this firmware doesn't know
  CHECK(ask("{\"layout\":\"side\",\"pic\":{\"name\":\"a1\",\"crc\":1,\"size\":900,\"w\":800,\"h\":480,\"bpp\":2}}", out));
  CHECK(out.has_lock && out.lock.layout == "side" && out.lock_pic.name.empty());
  CHECK(ask("{\"layout\":\"only\",\"pic\":{\"name\":\"../x\",\"crc\":1,\"size\":900,\"w\":800,\"h\":480,\"bpp\":2}}", out));
  CHECK(out.lock_pic.name.empty());
  CHECK(ask("{\"layout\":\"poster\",\"show\":{\"due\":true},\"pic\":null}", out));
  CHECK(out.has_lock && out.lock.layout == "due" && !out.lock.picture());
  CHECK(ask("", out));                                            // a server before 0.5.0
  CHECK(!out.has_lock);
}

TEST(the_lock_picture_comes_down_at_sleep_and_goes_up_in_greys) {
  LockSession s("side");
  Scene sc = s.offer("L1");
  s.start();
  std::string first = s.lastHello();
  CHECK(first.find("\"lock_cap\":1") != std::string::npos && first.find("\"fs_total\":") != std::string::npos);
  CHECK(first.find("lock_shown") == std::string::npos);           // nothing drawn yet
  s.sleep();
  CHECK(s.h.slept && s.h.count("/lock/L1") == 1);
  CHECK(s.h.screens.back() == "lock screen" && s.lastMode() == reka::Refresh::Grey);
  CHECK(s.onFlash().find("\"name\":\"L1\"") != std::string::npos && !s.h.files.count("/lock.new"));
  CHECK(s.h.settings["lockshown"] == "L1");
  dumpScreen(s.h, "lock_side");
  int wrong = 0;
  for (int y = 0; y < 480; y += 3)
    for (int x = 0; x < 520; x += 3) wrong += s.level(x, y) != sc.level(x, y);
  CHECK(wrong == 0);                                              // the picture as it came, four greys
  CHECK(inkIn(s.h, 520, 0, 556, 480) == 0);                       // paper between it and the column
  CHECK(inkIn(s.h, 556, 28, 800, 70) > 0);                        // the date
  CHECK(inkIn(s.h, 556, 92, 800, 220) > 0);                       // the count
  CHECK(inkIn(s.h, 556, 226, 800, 262) > 0);                      // "cards due"
  CHECK(inkIn(s.h, 556, 286, 800, 308) > 0);                      // when it synced
  CHECK(inkIn(s.h, 556, 318, 590, 332) > 0);                      // the battery
  CHECK(s.level(560, 420) == 3);                                  // the pill, black in both planes
  timerWake(s.h);
  CHECK(s.lastHello().find("\"lock_shown\":\"L1\"") != std::string::npos);
}

TEST(each_lock_layout_draws_what_it_shows) {
  {   // the picture full screen, a white box over its corner with the count and the battery
    LockSession s("badge");
    Scene sc = s.offer("B1");
    s.start();
    s.sleep();
    CHECK(s.h.screens.back() == "lock screen" && s.lastMode() == reka::Refresh::Grey);
    dumpScreen(s.h, "lock_badge");
    CHECK(inkIn(s.h, 44, 400, 260, 450) > 0);                     // "13 cards due"
    int box = 0, picture = 0;
    for (int y = 0; y < 480; y += 3)
      for (int x = 0; x < 800; x += 3) {
        bool in_box = x >= 24 && y >= 392 && y < 456 && x < 300;
        if (in_box && x > 40 && y > 396 && y < 400) box += s.level(x, y) != 0;   // paper above the words
        if (!in_box && (x < 20 || y < 388 || x > 400)) picture += s.level(x, y) != sc.level(x, y);
      }
    CHECK(box == 0 && picture == 0);
  }
  {   // the picture alone, every pixel of it
    LockSession s("only");
    Scene sc = s.offer("O1");
    s.start();
    s.sleep();
    dumpScreen(s.h, "lock_only");
    int wrong = 0;
    for (int y = 0; y < 480; y++)
      for (int x = 0; x < 800; x++) wrong += s.level(x, y) != sc.level(x, y);
    CHECK(wrong == 0 && s.lastMode() == reka::Refresh::Grey);
  }
  {   // black and white, the date and sync left out: the count moves up to the top
    LockSession s("side", 0);
    s.pic.lock_show = "{\"due\":true,\"date\":false,\"battery\":true,\"sync\":false}";
    Scene sc = s.offer("S1", 1);
    s.start();
    s.sleep();
    dumpScreen(s.h, "lock_side_bw");
    CHECK(s.h.last_low.empty() && s.lastMode() != reka::Refresh::Grey);
    CHECK(s.h.screens.back().rfind("lock screen", 0) == 0);
    CHECK(inkIn(s.h, 556, 28, 800, 150) > 0);                     // the count, where the date was
    CHECK(inkIn(s.h, 556, 286, 800, 300) == 0);                   // no sync line
    CHECK(inkIn(s.h, 556, 225, 590, 240) > 0);                    // the battery, right under "cards due"
    CHECK(s.level(100, 100) == sc.level(100, 100) && s.level(300, 460) == sc.level(300, 460));
  }
  {   // a picture in greys on a panel that has since gone black and white: its darker half
    LockSession s("only", 0);
    Scene sc = s.offer("G1", 2);
    s.start();
    s.sleep();
    int wrong = 0;
    for (int y = 0; y < 480; y += 2)
      for (int x = 0; x < 800; x += 2) wrong += s.level(x, y) != (sc.level(x, y) >= 2 ? 3 : 0);
    CHECK(wrong == 0 && s.h.last_low.empty());
  }
  {   // the count left out of the box: just the battery
    LockSession s("badge");
    s.pic.lock_show = "{\"due\":false,\"battery\":true}";
    Scene sc = s.offer("B2");
    s.start();
    s.sleep();
    dumpScreen(s.h, "lock_badge_battery");
    CHECK(inkIn(s.h, 44, 417, 77, 431) > 0);                      // the battery, 20 px in from the box's edge
    CHECK(s.level(30, 400) == 0 && s.level(90, 396) == 0);        // the box, 73 px wide
    CHECK(s.level(150, 396) == sc.level(150, 396) && s.level(100, 440) == sc.level(100, 440));
    int corners = 0;                                              // the picture's greys go on past the rounding
    for (int i = 0; i < 3; i++)
      for (int j = 0; i + j < 3; j++)
        corners += (s.level(24 + i, 392 + j) != sc.level(24 + i, 392 + j)) + (s.level(96 - i, 455 - j) != sc.level(96 - i, 455 - j));
    CHECK(corners == 0);
  }
}

TEST(no_lock_picture_falls_back_to_the_due_screen) {
  LockSession s("side");                                          // no pictures on the account: pic null
  s.start();
  s.sleep();
  CHECK(s.h.screens.back().rfind("sleep screen", 0) == 0 && s.h.count("/lock/") == 0);
  CHECK(s.level(400, 396) == 3 && s.h.settings["lockshown"].empty());   // "Press any key to start", in the middle
  dumpScreen(s.h, "lock_fallback_due");

  LockSession w("side");                                          // one the wrong size for the layout
  w.pic.lock("W1", 800, 2, Scene{800, 2}.bits());
  w.pic.lock_offer = "W1";
  w.start();
  w.sleep();
  CHECK(w.h.screens.back().rfind("sleep screen", 0) == 0 && w.h.count("/lock/") == 0);

  LockSession d("side");                                          // one that broke on flash
  d.offer("D1");
  d.start();
  d.sleep();
  std::string& file = d.h.files["/lock.z"];
  file[file.size() - 9] ^= 0x55;
  timerWake(d.h);
  CHECK(d.h.logged("lock picture is damaged, dropped"));
  CHECK(d.h.screens.back().rfind("sleep screen", 0) == 0 && d.onFlash().empty());
  timerWake(d.h);                                                 // and the next check-in fetches it again
  CHECK(d.h.count("/lock/D1") == 2 && d.h.screens.back() == "lock screen");
}

TEST(the_batch_room_leaves_out_the_lock_picture) {
  LockSession s("side");
  s.h.fs_bytes = 4096 * 1024;
  s.offer("R1");
  s.start();
  s.sleep();
  size_t lock = (s.h.files["/lock.z"].size() + 4095) / 4096 * 4096;
  CHECK(lock == 16 * 4096);                                       // 61 KB of greys, and its entry
  s.pic.stale = true;
  timerWake(s.h);
  CHECK(s.pic.issued == 2);
  std::vector<std::string> rooms;
  for (auto& c : s.h.calls)
    if (c.url.find("/batch") != std::string::npos) rooms.push_back(c.url.substr(c.url.find("room=")));
  CHECK(rooms.size() == 2);
  CHECK(rooms[0] == "room=" + std::to_string(1968 * 1024));       // no picture yet: half of what's past the reserve
  CHECK(rooms[1] == "room=" + std::to_string((4096 * 1024 - 160 * 1024 - lock) / 2));
}

TEST(a_lock_picture_that_fails_to_come_down_keeps_the_old_one) {
  LockSession s("side");
  s.offer("K1");
  s.start();
  s.sleep();
  CHECK(s.h.settings["lockshown"] == "K1");
  s.offer("K2");
  s.pic.lock_fails = true;                                        // the server answers 500
  s.session();
  CHECK(s.h.count("/lock/K2") == 1 && s.h.logged("lock picture didn't download, keeping the old one"));
  CHECK(s.onFlash().find("\"name\":\"K1\"") != std::string::npos && s.h.screens.back() == "lock screen");
  CHECK(s.h.settings["lockshown"] == "K1" && !s.h.files.count("/lock.new"));
  s.pic.lock_fails = false;
  s.offer("K3", 2, 12345);                                        // comes down, but not as promised
  s.session();
  CHECK(s.h.logged("lock picture is damaged, keeping the old one"));
  CHECK(s.onFlash().find("\"name\":\"K1\"") != std::string::npos && s.h.settings["lockshown"] == "K1");
  s.offer("K4");
  s.session();
  CHECK(s.onFlash().find("\"name\":\"K4\"") != std::string::npos && s.h.settings["lockshown"] == "K4");
}

TEST(a_timer_wake_leaves_the_lock_screen_alone_unless_it_changed) {
  LockSession s("side");
  s.offer("T1");
  s.start();
  s.sleep();
  int before = s.h.refreshes;
  timerWake(s.h);                                                 // same count, date, battery: nothing to redraw
  CHECK(s.h.slept && s.h.refreshes == before);
  s.pic.hello.due_now = 14;
  timerWake(s.h);                                                 // a new count: a whole grey refresh, never a window
  CHECK(s.h.refreshes == before + 1 && s.lastMode() == reka::Refresh::Grey && s.h.screens.back() == "lock screen");
  s.offer("T2");
  timerWake(s.h);                                                 // a new picture waits for a sleep someone sees
  CHECK(s.h.count("/lock/T2") == 0 && s.h.settings["lockshown"] == "T1" && s.h.refreshes == before + 1);
  s.pic.lock_change = "day";                                      // unless the account wants one each day
  timerWake(s.h);
  CHECK(s.h.count("/lock/T2") == 1 && s.h.settings["lockshown"] == "T2" && s.h.refreshes == before + 2);
  s.pic.lock_change = "sleep";
  s.offer("T3");
  s.session();                                                    // and someone saw this one go to sleep
  CHECK(s.h.count("/lock/T3") == 1 && s.h.settings["lockshown"] == "T3" && s.h.screens.back() == "lock screen");
  CHECK(std::count(s.h.modes.begin(), s.h.modes.end(), reka::Refresh::Window) == 0);
}

TEST(the_due_layout_gives_the_lock_picture_flash_back) {
  LockSession s("badge");
  s.offer("U1");
  s.start();
  s.sleep();
  CHECK(!s.onFlash().empty());
  s.pic.lock_layout = "due";
  s.pic.lock_offer.clear();
  timerWake(s.h);
  CHECK(s.onFlash().empty() && s.h.settings["lockpic"].empty() && s.h.settings["lockshown"].empty());
  CHECK(s.h.screens.back().rfind("sleep screen", 0) == 0 && s.lastMode() == reka::Refresh::Fast);   // greys wiped
  timerWake(s.h);
  CHECK(s.lastHello().find("lock_shown") == std::string::npos);
}

TEST(unlinked_the_lock_picture_and_layout_go_with_the_account) {
  LockSession s("side");
  s.offer("V1");
  s.start();
  s.sleep();
  CHECK(!s.onFlash().empty() && !s.h.settings["lock"].empty());
  auto ok = s.h.server;
  s.h.server = [&](const std::string& m, const std::string& url, const std::string& b) {
    if (url.find("/hello") != std::string::npos) return HttpResult{401, ""};
    return ok(m, url, b);
  };
  timerWake(s.h);
  CHECK(s.h.settings["token"].empty());
  CHECK(s.onFlash().empty() && s.h.settings["lock"].empty() && s.h.settings["lockpic"].empty());
  CHECK(s.h.settings["lockshown"].empty());
}

// ------------------------------------------------------------------ review log
TEST(review_log_counts_and_removes) {
  FakeHal h;
  reka::ReviewLog log(h);
  for (int g = 1; g <= 3; g++) {
    reka::Review r;
    r.card = "c" + std::to_string(g);
    r.grade = g;
    log.append(r);
  }
  CHECK(log.count() == 3);
  CHECK(log.all().size() == 3);
  log.remove({2});
  CHECK(log.count() == 2);
  auto all = log.all();
  CHECK(all.size() == 2 && all[0].rid == 1 && all[1].rid == 3);
  log.clear();
  CHECK(log.count() == 0);
}

int main() {
  for (auto& t : registry()) {
    int before = g_failures;
    t.fn();
    std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.name);
  }
  std::printf("\n%d checks, %d failed, %zu tests\n", g_checks, g_failures, registry().size());
  return g_failures ? 1 : 0;
}
