# Rekadeck device protocol

How a Rekadeck talks to its server. The hosted service at https://rekalyptus.com and the mock server in `server/`
both speak it, and the device side is `firmware/lib/rekacore/src/api.cpp`. Any server with these endpoints can run
a Rekadeck.

All bodies are JSON unless noted. Every call except linking carries `Authorization: Bearer <token>`. Any 401 makes
the device forget its token and go back to the link screen.

HTTPS from firmware 0.3.0 (`https://` server addresses; `http://` still works for a server on your own network).
The device trusts the root certificates bundled in `firmware/src/ca_roots.h`. It does not check certificate dates:
it has no clock until its first check-in, and that check-in is itself over HTTPS. Requests to the same server reuse
one connection (HTTP/1.1 keep-alive), so a batch download pays for one TLS handshake, not one per file.

## Linking (OAuth device-code style, like a smart TV)

**`POST /api/device/code`**

```json
{"hw": "rekadeck-1", "fw": "0.1.0", "screen": {"w": 800, "h": 480, "bpp": 1}}
```

```json
{"device_code": "long secret", "user_code": "M8D-87B", "verify_url": "http://host:8000/link",
 "interval_s": 3, "expires_s": 600}
```

The device shows `user_code`, the URL and a QR code for `verify_url?code=<user_code>`. `screen` tells the backend
what to render for this device, which is how other panels (OLED, LCD, a bigger e-paper) can work later.

**`POST /api/device/token`** every `interval_s`:

```json
{"device_code": "long secret"}
```

Returns `{"status": "pending"}`, `{"status": "expired"}`, or `{"status": "ok", "token": "...", "device_id": "dev_..."}`.

**`POST /api/device/unlink`** (empty body): the backend deletes the device and its token stops working. The
device calls this from Menu, then Unlink, after uploading whatever reviews it still holds.

## Check-in

**`POST /api/device/hello`** on the wake timer, when the device goes to sleep with reviews to upload, when the queue
is down to its last two cards (unless a check-in got through in the last 30 s), when the queue runs out, and from
Menu > Sync now. A key wake with cards on the device doesn't check in: the sync at the last sleep brought them, and
reviewing starts at once. Before firmware 0.3.5 the device also checked in on every key wake and after every
`checkin_every` reviews, which put a Syncing screen after the first card of every session.

Every check-in the keys have to wait for runs on a full "Syncing" screen, and the ones made while reviewing run
between cards (after a grade, before the next card) rather than behind the card on screen. Key presses made during
the sync are dropped.

```json
{"fw": "0.4.0", "battery": 82.0, "charging": false, "rtc_ms": 3781, "boot": 1678772037,
 "batch_id": "43e25531", "batch_version": 1, "cards_left": 17, "unsynced": 0,
 "mv": 3912, "usb": false, "awake_s": 2046, "wakes": 41, "timer_wakes": 7, "fail_streak": 0,
 "pics": 1, "greys": 1, "tone": 2}
```

`pics`, `greys` and `tone` (firmware 0.4.0 on) say what the device can do with pictures, see Picture cards. A batch
drawn for other values is stale.

From firmware 0.2.0 the device also reports its power budget since power-on, so a battery that drains too fast
can be traced from the server side: `mv` is the battery voltage, `awake_s` the total time spent awake, `wakes` and
`timer_wakes` how often it woke, and `fail_streak` how many check-ins before this one couldn't reach the server.
Comparing check-ins gives drain per hour asleep and per hour awake.

```json
{"server_ms": 1794035038314, "version": 2, "stale": true, "due_now": 13, "due_today": 20, "due_device": 11,
 "settings": {"idle_s": 120, "again_gap": 5, "clean_after_pct": 15, "checkin_every": 10,
              "wake_every_min": 240, "batch_limit": 60, "pic_clean": 2, "utc_offset_min": -360},
 "firmware": {"version": "0.3.1", "url": "/api/device/firmware/0.3.1", "size": 1180416,
              "sha256": "9f2c...64 hex characters"}}
```

`due_now` is the number the apps show. `due_device` is how many of those this device can show: the same scope and
daily limits, text cards, and image occlusion too for a device that sent `pics`. It is never more than
`due_now`. The sleep screen shows `due_device` as the count and the difference as "Plus N picture cards in the app".
A server without `due_device` is treated as if it sent `due_device = due_now`.

`firmware` is present only when the server has a newer release for this device (see Firmware updates); otherwise it
is absent or null.

`version` is the account's content version. It goes up whenever anything that changes what's due happens
elsewhere: a review on the phone, a new card, an edit. `stale` is true when the device's batch is from an older
version, or the device has run out of cards while some are due, or the last batch was cut short (the server
draws frames for about 10 seconds per batch and leaves the rest for the next one). It is also stale when the
device is down to half of its last batch (`cards_left`, at least its last two) and the account has at least five
more cards ready than that: the device's own reviews never make its batch stale, so before this it only refilled
once it had none left. A stale device downloads a new batch in the background and swaps it in between cards.

Settings, all owned by the server so they can change without a firmware update:

| Key | Meaning |
|---|---|
| idle_s | seconds without a key press before it sleeps |
| again_gap | cards shown before an Again card comes back |
| clean_after_pct | once partial refreshes have erased this much ink (percent of the panel's area), the next page turn uses a fast refresh to clear the ghosts |
| checkin_every | check in after this many reviews while awake. Firmware 0.3.5 and later ignore it |
| wake_every_min | the deep-sleep timer for quiet check-ins. While check-ins keep failing the device stretches it to two, then three times this |
| batch_limit | most cards per batch |
| pic_clean | how a card's picture goes up when it's new to the panel (firmware 0.5.2 and later): 2 a full refresh, 1 a fast one, 0 the usual page turn (a partial refresh, which draws the picture over the ghosts of the card before). A picture in four greys gets the clean refresh first, then its grey refresh. Revealing the answer, picking and notes leave the picture where it is and stay partial |
| utc_offset_min | the account's offset from UTC right now, in minutes, for the date on the screen. Sent on every check-in, so daylight saving changes reach the device |

The device clamps each one to a safe range before using it, so a bad value can't drain the battery or fill the flash:
idle_s 20 to 900, again_gap 1 to 50, clean_after_pct 5 to 60, checkin_every 3 to 100, wake_every_min 30 to 1440,
batch_limit 10 to 100, pic_clean 0 to 2, utc_offset_min -840 to 840. It also adds up to 10% of random delay to the wake timer and up to
30 minutes to the just-after-midnight wake, so devices in one time zone don't all check in at 12:01.

The user can change `idle_s` (60, 120, 300 or 600) and `wake_every_min` (60, 120, 240, 480 or 1440) on the device
page in the app (Settings > Devices > the device). The device picks them up at its next check-in, like any setting.

### Flash and lock screen (firmware 0.5.0)

Three more fields in the check-in request:

```json
{"fs_total": 1048576, "fs_free": 412000, "lock_cap": 1, "lock_shown": "3beb94124a3f3440"}
```

`fs_total` and `fs_free` are the file system's size and free bytes, for the storage bar on the device page.
`lock_cap: 1` says the device can draw a lock screen; only then does the response carry `lock`.
`lock_shown` is the name of the lock picture on the device now (the one it drew at its last sleep), or absent.

```json
"lock": {"layout": "side", "change": "sleep", "show": {"due": true, "date": true, "battery": true, "sync": false},
         "pic": {"name": "573e7c4683fa90ad", "crc": 2210381021, "size": 53112, "w": 520, "h": 480, "bpp": 2}}
```

`change` is the user's "New picture" choice, `sleep` (each time it sleeps) or `day` (once a day).

`layout` is one of:

| Layout | The sleep screen |
|---|---|
| due | today's screen: the due count and "Press any key to start". `pic` is null |
| side | the picture on the left (520 x 480), and beside it whichever of `show` are true: due count, date, battery, last sync |
| badge | the picture full screen (800 x 480), with a small box in a corner: due count and battery, as `show` allows |
| only | the picture full screen, nothing else |

`pic` is the picture to show next, drawn for this device's `greys` and `tone` at the size the layout leaves for it. It is
null when the layout shows none, the account has no lock pictures, or the picture could not be drawn; the device then
keeps the picture it has (or shows `due` if it has none). Download it with **`GET /api/device/lock/{name}`**, a zlib
stream with `X-Crc32` like a picture card's file, in the same plane format (`bpp` 2: high-bit plane, then low-bit
plane). Only a name a check-in offered this device downloads; anything else is 404.

The server rotates through the account's pictures in a random order and shows every one before any repeats. With
the user's "Each time it sleeps" it moves on once the device reports (`lock_shown`) that it has the picture it was
last offered; with "Once a day" it moves on when the account's local date changes.

Flash: the device keeps exactly one lock picture, outside the two batch halves. It subtracts the picture's blocks
before splitting the rest, `room = (fs_total - RESERVE - lock) / 2`, so a 52 KB picture costs a batch about three
text cards and an 80 KB one about five. It downloads the next picture during the sleep check-in into the empty
half, then replaces the old file; a failed download keeps the old one.

What the device does with it (firmware 0.5.0):

- It downloads an offered picture on the way to sleep, when the check-in that offered it went through during that
  wake. A wake nobody saw (a timer wake, or a check-in while it sits on USB) only downloads one when the device has
  no picture that fits the layout, or when `change` is `day`; so with `sleep` the picture changes after a session,
  not every few hours in an empty room.
- The file is `/lock.z`: a line of JSON (the `pic` entry), then the zlib stream as served. A new one is written beside
  it and renamed over it. When free space is short, the device first empties the spare batch half (the batch the last
  download replaced, which nothing reads again).
- With layout `due` it deletes its picture, so the flash goes back to cards. With a picture layout and `pic: null`
  it keeps what it has.
- Positions: `side` puts the picture at x 0 and a column at x 556 (date at y 28, count at
  y 92, "cards due" at y 226, last sync at y 286, battery at y 315, "Press any key" at y 396), moving up what is
  hidden; `badge` puts a white box with 14 px corners at (24, 392), 64 high.
- A picture in four greys goes up with a grey refresh and the panel is left alone when nothing on it changed (a
  timer wake with the same count and date). Any change is a whole grey refresh, never a windowed partial one. A black
  and white picture refreshes like the `due` screen, with a fast refresh when the picture itself changed.
- Unlinking (from the menu, or a 401) deletes the picture and the layout with the account's other data.

The hosted server keeps a record of every batch it issues (its cards, the cards new to the device, and the flash they
take, counted in whole 4 KB blocks the way the device counts them) and the `room` the device sent with it, for
"sent this week" and the storage breakdown on the device page.

## Firmware updates

When `hello` carries `firmware`, the device installs it the next time it goes to sleep, if it is on USB or has at
least 40% battery (and 3.7 V). From 0.3.2, a board with no battery reading at all (the gauge runs off the cell, so a
missing or dead cell silences it) counts as on USB while a computer is on its port, and check-ins leave out
`battery`, `charging` and `mv` when there's no reading rather than send placeholders. Also from 0.3.2, Menu > Info
and updates has Check (a check-in), Install (now, without the 24-hour wait after a failure, stopped only by a battery
known to be low) and Auto-update (off: offers wait for Install; kept in the device's `autoupd` setting). The install
goes like this:

1. `GET /api/device/firmware/<version>` (with the device's bearer token) returns the application image
   (`application/octet-stream`, with `Content-Length`). The device streams it into its spare app slot, checks
   `size` and `sha256` against what `hello` promised, and only then marks the slot to boot.
2. It restarts into the new firmware, which keeps the review log and settings and checks in as a freshly powered-on
   device (new `boot` id).
3. The new firmware confirms itself the first time it reaches sleep or completes a check-in. One that crashes before
   that is rolled back by the bootloader on the next reset, to the version that installed it.

A failed install (download cut short, wrong hash) is not retried for the same version within 24 hours. The server
decides who is offered what: per-device `settings.auto_update = 0` turns offers off, and releases come from a
`manifest.json` in the server's firmware folder (for the mock server, the folder in `REKASIM_FIRMWARE_DIR`):

```json
{"releases": [{"version": "0.3.1", "file": "rekadeck-0.3.1.bin", "size": 1180416, "sha256": "9f2c...",
               "channel": "stable"}]}
```

The device is offered the highest `stable` release whose version is newer than its own `fw` (dotted numbers compared
numerically). `tools/release.py` builds the image and writes this entry.

## Clocks

The device has no real-time clock, only a counter since power-on (`rtc_ms`) that keeps running through deep sleep
and drifts a few percent. `boot` is a random number picked at each power-on, so times from different power-ons
are never mixed up.

Each `hello` and `reviews` call gives the server a pair: the device's `rtc_ms` and the server's own time when the
request arrived. The server turns device times into real times by interpolating between the two nearest pairs from
the same boot, which also cancels steady drift. With a single pair it applies the offset. A review from a boot the
server never heard from gets the time it arrived.

The device uses the same idea in reverse to know what's due: server time now is roughly
`anchor_server + (rtc_ms - anchor_rtc)` from its last check-in.

## Cards

**`GET /api/device/batch?limit=60&pics=1&greys=1&tone=2&room=884736`**: cards due within the next 24 hours, earliest
first. Everything after `limit` is about pictures and only sent by a device that shows them.

```json
{"batch_id": "987a94fa", "version": 2, "issued_ms": 1794035038314,
 "assets": [{"name": "question", "crc": 123, "size": 412}, {"name": "choice", "crc": 456, "size": 380}],
 "cards": [
   {"id": "c01", "rev": 3, "kind": "basic", "crc": 2271245102, "size": 3310, "due_ms": 1794035000000,
    "hide": [[214, 432]], "qstrip": "question", "choices": null},
   {"id": "m01", "rev": 7, "kind": "choice", "crc": 99812345, "size": 2967, "due_ms": 1794035100000,
    "hide": [[150, 292]], "qstrip": "choice",
    "choices": {"boxes": [[8, 296, 184, 120], [208, 296, 184, 120], [408, 296, 184, 120], [608, 296, 184, 120]],
                "correct": 0}}
 ]}
```

**`GET /api/device/frame/<id>?rev=<rev>`** and **`GET /api/device/asset/<name>`** return zlib-compressed bytes
(`application/octet-stream`).

A frame is the card's answer screen at full size: 800 x 480, 1 bit per pixel, rows of 100 bytes, most significant
bit first, 1 = black. `crc` is the CRC-32 of the uncompressed frame, and the device checks it after inflating.

The device builds the question screen itself from the same frame: it whites out the row bands in `hide` and pastes
the `qstrip` asset (an 800 x 48 key-label strip) over rows 432 to 480. So one download covers both sides of a card.
For a choice card, `boxes` (x, y, w, h) are the four answer boxes, one above each key. After a pick the device
inverts the correct box and draws a thick frame around the one picked.

### Picture cards

From firmware 0.4.0. A device that sends `pics=1` with its batch request gets cards with pictures as well. The other
three parameters:

| Parameter | Meaning |
|---|---|
| greys | 0: black and white only. 1: the panel has four greys, and text can change beside them. 2: it has greys, but a change beside them takes another full grey refresh. Set by Hardware check > Pictures, 0 until that has been run |
| tone | 1 to 4: which of the check's four shadings looked most even, 0 for never asked. Their gammas are 0.7, 0.85, 1.0 and 1.2 |
| room | bytes of flash the batch may fill. Every file takes whole 4 KB blocks |

The manifest then lists the pictures, and cards refer to them:

```json
{"assets": [{"name": "question_zoom", "crc": 91, "size": 455}],
 "pics": [{"name": "0f3a91c2e77b5d10", "crc": 881273, "size": 9423, "w": 510, "h": 352, "bpp": 2},
          {"name": "a91c20f3b5d10e77", "crc": 112903, "size": 24110, "w": 625, "h": 432, "bpp": 2}],
 "cards": [
   {"id": "o01", "rev": 3, "kind": "basic", "crc": 2271, "size": 1610, "due_ms": 1794035000000,
    "hide": [], "qstrip": "question_zoom", "choices": null,
    "pic": {"name": "0f3a91c2e77b5d10", "x": 144, "y": 76},
    "masks": [[478, 101, 106, 15, 3], [474, 237, 78, 23, 2]],
    "patch": [48, 40, 704, 30],
    "zoom": {"name": "a91c20f3b5d10e77", "x": 80, "y": 0, "masks": [[556, 220, 96, 18, 2]]}}
 ]}
```

**`GET /api/device/pic/<name>`** returns a picture's zlib-compressed bitmap: rows of `(w + 7) / 8` bytes, most
significant bit first, unused bits at the end of a row 0. With `bpp` 1, 1 = black. With `bpp` 2 there are two such
planes, the high bit of every pixel and then the low one: 0 white, 1 light grey, 2 dark grey, 3 black. `crc` is of the
uncompressed bytes. A picture is a file of its own so that cards showing the same one (the labels of a diagram) share
it; the frame holds only the words, and the device adds the picture's ink to it at `x`, `y`. `x` is a multiple of 8.

- `masks` are boxes `[x, y, w, h, style]` painted over the finished card. 0: blank. 1: outlined. 2: the one being asked
  about, a heavier outline and a question mark. 3: outlined, and covered in the answer view too (the diagram's other
  labels). Styles 0 to 2 are only there in the question view.
- `patch` is a rectangle `[x, y, w, h]` (`x` and `w` multiples of 8) whose question-view pixels follow the frame's 48000
  bytes in the same file, `w / 8 * h` bytes. The frame's `crc` covers both. It lets an answer take the question's place
  when there isn't room for both beside a picture.
- `zoom` is the picture again at up to 800 x 432, shown full screen while nothing else is. Holding key 2 or 3 brings it
  up, any key goes back. Leave it out when it wouldn't be much bigger, and use the plain `qstrip` then.

The device checks every reference when it reads the manifest: a card whose picture isn't listed, or would reach past the
screen, is dropped. It also drops what doesn't fit its flash, bigger pictures first.

**Greys.** A card with a `bpp` 2 picture is turned to with the panel's four-grey refresh (about 2 s, flashing), its answer
comes up with a partial refresh limited to what changed, and the next screen starts from a full one, since a partial
refresh would take light grey for white and leave it there.

Downloads go into a second slot on flash, one file per loop pass while no key is pressed. Frames whose CRC matches
one already on board are copied instead of downloaded. When everything checks out, the new manifest is written and
the active slot flips, so a half-finished download never touches the cards in use.

A sync has a time limit (20 s on the way to sleep, 60 s on a timer wake), and a whole batch can take longer than that.
From firmware 0.5.1 a download cut short is not thrown away: the second slot keeps a journal (`staged.txt`) of each
file that is whole on flash, and the next download keeps those the new batch still lists with the same CRC, removes
the rest, and fetches only what is missing. Before 0.5.1 each sync emptied the slot and started over, so a batch that
never fit in one sync never landed, and the cards on the device ran out.

## Reviews

**`POST /api/device/reviews`**, in chunks of 50:

```json
{"boot": 1678772037, "rtc_ms": 412004,
 "reviews": [{"rid": 41, "card": "c01", "g": 3, "shown": 398100, "revealed": 401230, "graded": 403002,
              "choice": -1, "boot": 1678772037}]}
```

```json
{"accepted": [41], "server_ms": 1794035038314, "version": 3}
```

- `g`: 1 Again, 2 Hard, 3 Good, 4 Easy, 0 skipped (logged but not scheduled)
- `choice`: the answer box picked on a choice card (0 to 3), or -1
- `rid`: the device's own review counter. The device keeps every review in an append-only log on flash and only
  deletes the ones listed in `accepted`, so the backend has to treat a repeated `(device, rid)` as already stored
  and still list it in `accepted`.
