#include "store.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vendor/ArduinoJson.h"

namespace reka {

static const char* LOG_PATH = "/reviews.log";

int CardStore::activeSlot() {
  std::string s;
  return hal_.getSetting("slot", s) && s == "1" ? 1 : 0;
}

const PicMeta* Manifest::pic(const std::string& name) const {
  if (name.empty()) return nullptr;
  for (auto& p : pics)
    if (p.name == name) return &p;
  return nullptr;
}

// Everything a manifest says about where pixels go is checked here, once: drawing trusts it afterwards
static Mask readBox(JsonArrayConst a) {
  Mask m;
  m.x = std::max(0, a[0] | 0);
  m.y = std::max(0, a[1] | 0);
  m.w = std::min(SCREEN_W - m.x, a[2] | 0);
  m.h = std::min(SCREEN_H - m.y, a[3] | 0);
  m.style = a[4] | 0;
  if (m.x >= SCREEN_W || m.y >= SCREEN_H || m.w <= 0 || m.h <= 0) m = Mask{};
  return m;
}

static std::vector<Mask> readMasks(JsonArrayConst list) {
  std::vector<Mask> out;
  for (JsonArrayConst a : list) {
    Mask m = readBox(a);
    if (m.w && out.size() < 64) out.push_back(m);
  }
  return out;
}

bool Manifest::parse(const std::string& json) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) return false;
  *this = Manifest{};
  batch_id = doc["batch_id"] | "";
  version = doc["version"] | 0;
  for (JsonObject a : doc["assets"].as<JsonArray>()) assets.emplace_back(a["name"] | "", a["crc"] | 0u);
  for (JsonObject p : doc["pics"].as<JsonArray>()) {
    PicMeta m;
    m.name = p["name"] | "";
    m.crc = p["crc"] | 0u;
    m.size = p["size"] | 0u;
    m.w = p["w"] | 0;
    m.h = p["h"] | 0;
    m.bpp = p["bpp"] | 1;
    if (m.valid()) pics.push_back(std::move(m));
  }
  auto readRef = [this](JsonObjectConst o) {
    PicRef r;
    r.name = o["name"] | "";
    r.x = o["x"] | 0;
    r.y = o["y"] | 0;
    const PicMeta* p = pic(r.name);
    if (!p || r.x < 0 || r.y < 0 || (r.x & 7) || r.x + (p->w + 7) / 8 * 8 > SCREEN_W || r.y + p->h > SCREEN_H) r = PicRef{};
    return r;
  };
  for (JsonObject c : doc["cards"].as<JsonArray>()) {
    CardMeta m;
    m.id = c["id"] | "";
    m.rev = c["rev"] | 0;
    m.choice = std::string(c["kind"] | "basic") == "choice";
    m.crc = c["crc"] | 0u;
    m.size = c["size"] | 0u;
    m.due_ms = c["due_ms"] | (uint64_t)0;
    m.qstrip = c["qstrip"] | "";
    for (JsonArray h : c["hide"].as<JsonArray>()) m.hide.emplace_back(h[0] | 0, h[1] | 0);
    m.masks = readMasks(c["masks"].as<JsonArrayConst>());
    if (c["pic"].is<JsonObject>()) {
      m.pic = readRef(c["pic"]);
      if (m.pic.name.empty()) continue;   // a picture card without its picture asks about nothing
    }
    if (c["zoom"].is<JsonObject>()) {
      m.zoom = readRef(c["zoom"]);
      m.zoom_masks = readMasks(c["zoom"]["masks"].as<JsonArrayConst>());
    }
    if (c["patch"].is<JsonArray>()) {
      Mask p = readBox(c["patch"].as<JsonArrayConst>());
      if (!p.w || (p.x & 7) || (p.w & 7)) continue;   // the question is in it
      m.patch = p;
    }
    if (m.choice) {
      int i = 0;
      for (JsonArray b : c["choices"]["boxes"].as<JsonArray>()) {
        if (i >= 4) break;
        for (int k = 0; k < 4; k++) m.boxes[i][k] = b[k] | 0;
        i++;
      }
      m.correct = c["choices"]["correct"] | -1;
    }
    cards.push_back(std::move(m));
  }
  return true;
}

bool CardStore::load() {
  m_ = Manifest{};
  done_.clear();
  std::string dir = slotDir(activeSlot()), json, done;
  if (!hal_.readFile((dir + "/manifest.json").c_str(), json)) return false;
  if (!m_.parse(json)) return false;
  if (hal_.readFile((dir + "/done.txt").c_str(), done)) {
    size_t a = 0;
    while (a < done.size()) {
      size_t b = done.find('\n', a);
      if (b == std::string::npos) b = done.size();
      if (b > a) done_.insert(done.substr(a, b - a));
      a = b + 1;
    }
  }
  return true;
}

void CardStore::clear() {
  hal_.removeDir(slotDir(0).c_str());
  hal_.removeDir(slotDir(1).c_str());
  hal_.setSetting("slot", "0");
  load();
}

void CardStore::markDone(const std::string& id) {
  if (!done_.insert(id).second) return;
  std::string line = id + "\n";
  hal_.writeFile((slotDir(activeSlot()) + "/done.txt").c_str(), line.data(), line.size(), true);
}

void CardStore::unmarkDone(const std::string& id) {
  if (!done_.erase(id)) return;
  std::string all;
  for (auto& d : done_) all += d + "\n";
  hal_.writeFile((slotDir(activeSlot()) + "/done.txt").c_str(), all.data(), all.size());
}

bool CardStore::readFrame(const CardMeta& c, std::string& z) {
  return hal_.readFile((slotDir(activeSlot()) + "/c_" + c.id + ".z").c_str(), z);
}

bool CardStore::readAsset(const std::string& name, std::string& z) {
  return hal_.readFile((slotDir(activeSlot()) + "/a_" + name + ".z").c_str(), z);
}

bool CardStore::readPic(const std::string& name, std::string& z) {
  return hal_.readFile((slotDir(activeSlot()) + "/p_" + name + ".z").c_str(), z);
}

uint32_t CardStore::assetCrc(const std::string& name) const {
  for (auto& a : m_.assets)
    if (a.first == name) return a.second;
  return 0;
}

std::string CardStore::stagingPath(const std::string& file) const {
  std::string s;
  int staging = (hal_.getSetting("slot", s) && s == "1") ? 0 : 1;
  return slotDir(staging) + "/" + file;
}

void CardStore::beginStaging() {
  hal_.removeDir(stagingPath("").c_str());
}

// One line per whole file: "<name> <crc> <bytes> <zsize>". A line cut off by a reset doesn't parse and its file is
// fetched again.
static const char* JOURNAL = "staged.txt";

bool CardStore::stagingResumable() const {
  std::string j;
  return hal_.readFile(stagingPath(JOURNAL).c_str(), j);
}

std::map<std::string, CardStore::Staged> CardStore::staged() const {
  std::map<std::string, Staged> out;
  std::string j;
  if (!hal_.readFile(stagingPath(JOURNAL).c_str(), j)) return out;
  size_t a = 0;
  while (a < j.size()) {
    size_t b = j.find('\n', a);
    if (b == std::string::npos) break;   // no newline yet: the write that was adding it didn't finish
    char name[96];
    unsigned long crc = 0, bytes = 0, zsize = 0;
    std::string line = j.substr(a, b - a);
    if (sscanf(line.c_str(), "%95s %lu %lu %lu", name, &crc, &bytes, &zsize) == 4 && zsize > 0)
      out[name] = Staged{(uint32_t)crc, (size_t)bytes, (size_t)zsize};
    a = b + 1;
  }
  return out;
}

void CardStore::startJournal() {
  hal_.writeFile(stagingPath(JOURNAL).c_str(), "", 0);
}

bool CardStore::noteStaged(const std::string& name, const Staged& s) {
  char line[160];
  snprintf(line, sizeof line, "%s %lu %lu %lu\n", name.c_str(), (unsigned long)s.crc, (unsigned long)s.bytes,
           (unsigned long)s.zsize);
  return hal_.writeFile(stagingPath(JOURNAL).c_str(), line, strlen(line), true);
}

void CardStore::keepStaged(const std::map<std::string, Staged>& keep) {
  for (auto& f : staged())
    if (!keep.count(f.first)) hal_.removeFile(stagingPath(f.first).c_str());
  std::string j;
  for (auto& f : keep) {
    char line[160];
    snprintf(line, sizeof line, "%s %lu %lu %lu\n", f.first.c_str(), (unsigned long)f.second.crc,
             (unsigned long)f.second.bytes, (unsigned long)f.second.zsize);
    j += line;
  }
  hal_.writeFile(stagingPath(JOURNAL).c_str(), j.data(), j.size());
}

bool CardStore::commitStaging(const std::string& manifest_json) {
  std::string path = stagingPath("manifest.json");
  if (!hal_.writeFile(path.c_str(), manifest_json.data(), manifest_json.size())) return false;
  hal_.removeFile(stagingPath("done.txt").c_str());
  // A whole batch now, not one to pick up from: when this slot is the spare again, the next download empties it
  hal_.removeFile(stagingPath(JOURNAL).c_str());
  hal_.setSetting("slot", activeSlot() ? "0" : "1");
  return load();
}

// ------------------------------------------------------------------ review log, one JSON object per line
std::string ReviewLog::encode(const Review& r) {
  char buf[200];
  snprintf(buf, sizeof buf,
           "{\"rid\":%lu,\"card\":\"%s\",\"g\":%d,\"shown\":%llu,\"revealed\":%llu,\"graded\":%llu,\"choice\":%d,\"boot\":%lu}\n",
           (unsigned long)r.rid, r.card.c_str(), r.grade, (unsigned long long)r.shown, (unsigned long long)r.revealed,
           (unsigned long long)r.graded, r.choice, (unsigned long)r.boot);
  return buf;
}

bool ReviewLog::decode(const std::string& line, Review& r) {
  JsonDocument doc;
  if (deserializeJson(doc, line)) return false;
  r.rid = doc["rid"] | 0u;
  r.card = doc["card"] | "";
  r.grade = doc["g"] | 0;
  r.shown = doc["shown"] | (uint64_t)0;
  r.revealed = doc["revealed"] | (uint64_t)0;
  r.graded = doc["graded"] | (uint64_t)0;
  r.choice = doc["choice"] | -1;
  r.boot = doc["boot"] | 0u;
  return r.rid != 0;
}

void ReviewLog::append(Review r) {
  std::string s;
  uint32_t rid = hal_.getSetting("rid", s) ? (uint32_t)strtoul(s.c_str(), nullptr, 10) : 0;
  r.rid = ++rid;
  hal_.setSetting("rid", std::to_string(rid));
  std::string line = encode(r);
  hal_.writeFile(LOG_PATH, line.data(), line.size(), true);
}

std::vector<Review> ReviewLog::all() {
  std::vector<Review> out;
  std::string data;
  if (!hal_.readFile(LOG_PATH, data)) return out;
  size_t a = 0;
  while (a < data.size()) {
    size_t b = data.find('\n', a);
    if (b == std::string::npos) b = data.size();
    Review r;
    if (b > a && decode(data.substr(a, b - a), r)) out.push_back(r);
    a = b + 1;
  }
  return out;
}

void ReviewLog::remove(const std::set<uint32_t>& rids) {
  std::string keep;
  for (auto& r : all())
    if (!rids.count(r.rid)) keep += encode(r);
  if (keep.empty()) {
    hal_.removeFile(LOG_PATH);
  } else {
    hal_.writeFile("/reviews.tmp", keep.data(), keep.size());
    hal_.renameFile("/reviews.tmp", LOG_PATH);
  }
}

bool ReviewLog::popLast(Review& out) {
  auto rs = all();
  if (rs.empty()) return false;
  out = rs.back();
  remove({out.rid});
  return true;
}

size_t ReviewLog::count() {
  // Asked on every status line, so count the lines rather than parse each one
  std::string data;
  if (!hal_.readFile(LOG_PATH, data)) return 0;
  size_t n = 0, a = 0;
  while (a < data.size()) {
    size_t b = data.find('\n', a);
    if (b == std::string::npos) b = data.size();
    if (b > a + 1) n++;
    a = b + 1;
  }
  return n;
}

void ReviewLog::clear() { hal_.removeFile(LOG_PATH); }

}  // namespace reka
