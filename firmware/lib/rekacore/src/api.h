// Client for the Rekalyptus device API (see PROTOCOL.md). Every call is one short HTTP request.
#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "hal.h"
#include "store.h"

namespace reka {

enum class Net : uint8_t { Ok, Offline, Unauthorized, Failed };

struct LinkCode {
  std::string device_code, user_code, verify_url;
  uint32_t interval_s = 3, expires_s = 600;
};

// The sleep screen the account picked in the app (PROTOCOL.md "Flash and lock screen"): the due count as before
// ("due"), or one of the user's pictures with the count beside it ("side"), in a box over it ("badge"), or alone ("only")
struct LockScreen {
  std::string layout = "due";
  std::string change = "sleep";   // a new picture each time it sleeps ("sleep") or once a day ("day")
  bool due = true, date = true, battery = true, sync = false;   // what goes with the picture, where the layout has room
  bool picture() const { return layout == "side" || layout == "badge" || layout == "only"; }
  int picW() const { return layout == "side" ? 520 : SCREEN_W; }   // the picture's size on this layout, SCREEN_H high
  bool fits(const PicMeta& p) const { return picture() && p.valid() && p.w == picW() && p.h == SCREEN_H; }
  std::string json() const;            // for the "lock" setting
  void parse(const std::string& json);
};

struct Hello {
  uint64_t server_ms = 0;
  int version = 0;
  bool stale = false;
  uint32_t due_now = 0, due_today = 0;
  uint32_t due_device = 0;       // of due_now, the ones this device can show (the rest are picture cards)
  std::string settings_json;     // cached as-is in the "cfg" setting
  std::string fw_version, fw_url, fw_sha256;   // a newer firmware on offer, fw_version empty if none
  uint32_t fw_size = 0;
  bool has_lock = false;         // the answer had a lock block (it does once the device says lock_cap)
  LockScreen lock;
  PicMeta lock_pic;              // the picture to show on it next, name "" for none on offer or none that fits
};

// The flash and the sleep screen, for the device page: sent with every check-in from 0.5.0
struct FlashInfo {
  size_t total = 0, free = 0;    // the file system's bytes
  std::string lock_shown;        // the lock picture the device drew at its last sleep, "" for none
};

struct Settings {
  // checkin_every is still read, but from 0.3.5 the device no longer checks in every so many reviews (PROTOCOL.md)
  uint32_t idle_s = 120, again_gap = 5, clean_after_pct = 15, checkin_every = 10, wake_every_min = 240, batch_limit = 60;
  // A card's picture goes up on a clean panel: 2 a full refresh, 1 a fast one, 0 whatever the page turn would use
  uint32_t pic_clean = 2;
  int32_t utc_offset_min = 0;   // the account's time zone, for the date on screen
  // Every value is clamped to a range the device can live with (PROTOCOL.md): the server is trusted, but a typo in
  // a device's settings shouldn't wake it every minute or ask for more cards than the flash holds
  void parse(const std::string& json);
};

// What this device can do with pictures, sent with every check-in and batch request
struct Pictures {
  bool on = true;     // enough memory for them at all
  int greys = 0;      // 0: black and white only. 1: four greys, and text can change beside them. 2: four greys, but a
                      // change next to them takes a whole grey refresh. Set by Hardware check > Pictures.
  int tone = 0;       // 1 to 4: which shading looked most even on this panel, 0 for never asked
};

constexpr const char* FW_VERSION = "0.5.2";

class Api {
 public:
  Api(Hal& hal) : hal_(hal) {}
  void configure(const std::string& server, const std::string& token) {
    server_ = server;
    token_ = token;
  }
  Net requestCode(LinkCode& out);
  Net pollToken(const std::string& device_code, std::string& token, bool& expired);  // Ok + empty token = pending
  Net hello(const std::string& batch_id, int batch_version, uint32_t cards_left, uint32_t unsynced, const Pictures& pics,
            const FlashInfo& flash, Hello& out);
  Net manifest(uint32_t limit, const Pictures& pics, size_t room, std::string& json);   // room: flash bytes for the batch
  Net blob(const std::string& path, std::string& out);           // "frame/<id>?rev=N", "asset/<name>", "pic/<name>" or "lock/<name>"
  Net ping();                                                    // does anything answer at the server address?
  Net upload(const std::vector<Review>& reviews, std::set<uint32_t>& accepted);
  Net unlink();                                                  // tells the server to forget this device

 private:
  Net call(const char* method, const std::string& path, const std::string& body, std::string& out, uint32_t timeout_ms = 8000);
  Hal& hal_;
  std::string server_, token_;
};

}  // namespace reka
