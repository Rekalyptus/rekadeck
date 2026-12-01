// On-flash state: the current batch of cards (two slots, so a new batch only replaces the old one once every
// frame in it checked out) and the review log (kept until the server confirms each review).
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "hal.h"

namespace reka {

// A picture: its own file, so cards that show the same one (the labels of one diagram) share it.
struct PicMeta {
  std::string name;                  // what it's called on the server and on flash
  uint32_t crc = 0, size = 0;        // of the bitmap, and compressed bytes
  int w = 0, h = 0, bpp = 1;         // bpp 2 is four greys: the high-bit plane, then the low-bit plane
  size_t plane() const { return (size_t)((w + 7) / 8) * h; }
  size_t bytes() const { return plane() * bpp; }
  bool valid() const { return !name.empty() && w > 0 && w <= SCREEN_W && h > 0 && h <= SCREEN_H && (bpp == 1 || bpp == 2); }
};

struct PicRef { std::string name; int x = 0, y = 0; };   // where a picture goes, "" for none. x is a multiple of 8

// A box over the card in the question view. style 0: blank, 1: outlined, 2: the one being asked about, 3: outlined, and
// covered on the answer too (the other labels of a diagram)
struct Mask { int x = 0, y = 0, w = 0, h = 0, style = 0; };

struct CardMeta {
  std::string id;
  int rev = 0;
  bool choice = false;
  uint32_t crc = 0;
  uint32_t size = 0;                 // compressed frame bytes, from the manifest (0 if it didn't say)
  uint64_t due_ms = 0;               // server time
  std::vector<std::pair<int, int>> hide;  // row bands blanked in the question view
  std::vector<Mask> masks, zoom_masks;    // boxes covered in the question view, and the same on the bigger picture
  PicRef pic, zoom;                       // the card's picture, and a bigger one to show full screen
  Mask patch;                             // a rectangle whose question-view pixels follow the frame in its file
  std::string qstrip;                // asset pasted over the strip in the question view ("" for none)
  int boxes[4][4] = {};              // choice cards: x, y, w, h of each option, left to right
  int correct = -1;
  size_t patchBytes() const { return (size_t)(patch.w / 8) * patch.h; }
  size_t frameBytes() const { return FB_BYTES + patchBytes(); }
};

// What a batch lists: see PROTOCOL.md
struct Manifest {
  std::string batch_id;
  int version = 0;
  std::vector<std::pair<std::string, uint32_t>> assets;
  std::vector<PicMeta> pics;
  std::vector<CardMeta> cards;
  // False if it isn't a manifest. A reference to a picture that isn't listed or doesn't fit the screen is dropped, and
  // a card that can't do without it goes with it.
  bool parse(const std::string& json);
  const PicMeta* pic(const std::string& name) const;
};

class CardStore {
 public:
  explicit CardStore(Hal& hal) : hal_(hal) {}
  bool load();                                    // the active slot's manifest and done list
  void clear();                                   // forget every card, used when the device is unlinked
  const std::vector<CardMeta>& cards() const { return m_.cards; }
  const std::string& batchId() const { return m_.batch_id; }
  int version() const { return m_.version; }
  bool isDone(const std::string& id) const { return done_.count(id) > 0; }
  void markDone(const std::string& id);
  void unmarkDone(const std::string& id);
  bool readFrame(const CardMeta& c, std::string& z);
  bool readAsset(const std::string& name, std::string& z);
  uint32_t assetCrc(const std::string& name) const;
  const std::vector<std::pair<std::string, uint32_t>>& assets() const { return m_.assets; }
  const PicMeta* pic(const std::string& name) const { return m_.pic(name); }
  bool readPic(const std::string& name, std::string& z);

  // downloading into the other slot
  std::string stagingPath(const std::string& file) const;
  void beginStaging();
  bool commitStaging(const std::string& manifest_json);   // parses, writes the manifest, flips the active slot

  // A download cut short (the sync's time ran out, or the device went to sleep) leaves its files in the other slot,
  // each listed in a journal once it's whole on flash. The next download picks up from them instead of starting over.
  struct Staged { uint32_t crc = 0; size_t bytes = 0, zsize = 0; };   // bytes once inflated, zsize as stored
  bool stagingResumable() const;                          // the other slot holds a download cut short
  std::map<std::string, Staged> staged() const;           // its files, by name
  void startJournal();                                    // a download into an empty slot begins
  bool noteStaged(const std::string& name, const Staged& s);
  void keepStaged(const std::map<std::string, Staged>& keep);   // removes the rest, files and journal lines

 private:
  std::string slotDir(int slot) const { return slot ? "/s1" : "/s0"; }
  int activeSlot();
  Hal& hal_;
  Manifest m_;
  std::set<std::string> done_;
};

struct Review {
  uint32_t rid = 0;
  std::string card;
  int grade = 0;            // 1 Again, 2 Hard, 3 Good, 4 Easy, 0 skipped
  uint64_t shown = 0, revealed = 0, graded = 0;   // device clock (rtcMs)
  int choice = -1;
  uint32_t boot = 0;
};

class ReviewLog {
 public:
  explicit ReviewLog(Hal& hal) : hal_(hal) {}
  void append(Review r);                       // assigns the next review id
  std::vector<Review> all();
  void remove(const std::set<uint32_t>& rids);
  bool popLast(Review& out);                   // for undo, only works while the review hasn't synced
  size_t count();
  void clear();

 private:
  static std::string encode(const Review& r);
  static bool decode(const std::string& line, Review& r);
  Hal& hal_;
};

}  // namespace reka
