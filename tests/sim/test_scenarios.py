"""End-to-end scenarios: the real device core in the simulator, syncing with the mock server.

Each test starts from a device that has just linked itself and is showing its first card (see conftest.py).
Menu positions, counted upward from "Back to cards" (the menu wraps): 1 Sleep now, 2 Erase, 4 Wi-Fi setup,
5 Hardware check.
"""

import hashlib
import json
import os
import time

import pytest

UP_SLEEP, UP_ERASE, UP_WIFI, UP_CHECK = 1, 2, 4, 5


def grade(sim, n: int) -> None:
    for _ in range(n):
        sim.key(3)   # reveal
        sim.settle()
        sim.key(3)   # Good
        sim.settle()   # a picture card is turned with a slow refresh, and two taps during one count once


def test_first_sync_shows_a_card_and_turns_the_radio_off(sim):
    whys = [r["why"] for r in sim.refreshes()]
    assert "first card" in whys
    assert not sim.state()["wifi"]   # off between check-ins


def test_a_second_key_3_during_a_refresh_still_counts(sim):
    """Reveal, then grade before the reveal's refresh has finished: the old key logic lost the second tap."""
    mark = sim.mark()
    sim.key(3, then=0.02)                # reveal: the refresh starts while the key is still down
    sim.key(3, then=1.0)                 # Good, pressed during that refresh
    sim.wait_log("key 3 in review")
    sim.wait_log("key 3 in review")
    assert sum("key 3 in review" in line for line in sim.history[mark:]) == 2


@pytest.mark.server_env(REKASIM_APP_ONLY="3")
def test_picture_cards_are_counted_apart(sim):
    assert sim.logged("on this device")
    line = next(l for l in sim.history if l.startswith("checked in"))
    due, here = int(line.split(", ")[1].split()[0]), int(line.split(", ")[2].split()[0])
    assert here == due - 3


def test_offline_reviews_wait_on_the_device_and_upload_later(sim):
    sim.control(router=False)
    grade(sim, 2)
    sim.menu()
    sim.menu_pick(UP_SLEEP)
    sim.wait_log("sync failed: wi-fi didn't connect (1 in a row)")
    sim.wait_log("deep sleep, timer set for")
    assert sim.state()["asleep"]
    assert not sim.logged("sync failed: wi-fi didn't connect (2 in a row)")   # tried once, not again on the way down

    sim.control(router=True)
    mark = sim.mark()
    sim.key(2)   # wake: the first card shows straight away, from the cards on the device
    sim.settle()
    time.sleep(0.3)   # a tap within 20 ms of the card coming up can still be taken for the key that woke it
    grade(sim, 3)
    sim.settle()
    # reviewing doesn't stop to sync (firmware 0.3.5): the radio stays off and the reviews wait on the device
    assert not sim.logged("wifi connected", since=mark)
    assert not sim.logged("uploaded", since=mark)
    sim.menu()
    sim.menu_pick(UP_SLEEP)
    sim.wait_log("uploaded 5 reviews")           # the two from offline and these three, on the way to sleep
    sim.wait_log("checked in")
    assert "syncing" in [r["why"] for r in sim.refreshes()]


def start_check(sim) -> None:
    """Open the hardware check, start it, and answer the screen question once the pattern is up."""
    sim.menu()
    sim.menu_pick(UP_CHECK)
    sim.key(3, then=0)                   # Start: the test pattern
    sim.settle()
    sim.key(3, then=0)                   # Yes, the picture is right
    sim.wait_log("check: Screen ok")
    sim.settle()                         # the keys page is up


def test_hardware_check_walks_every_part(sim):
    start_check(sim)
    for k in (1, 2, 4, 3):
        sim.key(k, then=0.5)
    sim.wait_log("check: Keys ok, All four respond")
    sim.wait_log("check: Battery ok")
    sim.key(3, then=0.5)                 # Continue, then plug USB in
    sim.control(usb=True)
    sim.wait_log("check: Charging ok")
    sim.wait_log("check: Storage ok")
    sim.wait_log("check: Wi-Fi ok")
    sim.wait_log("check: Server ok")
    sim.control(usb=False)


def test_hardware_check_reports_a_dead_key_and_no_charging(sim):
    start_check(sim)
    for k in (1, 2, 3):                  # key 4 "broken"
        sim.key(k, then=0.5)
    sim.wait_log("check: Keys problem, No press from key 4", timeout=45)
    sim.key(3, then=0.5)                 # Continue, and never plug in
    sim.wait_log("check: Charging problem, No rise in 40 s", timeout=60)


def test_erase_forgets_everything_and_starts_setup_again(sim, tmp_path):
    sim.control(skip_setup=False)        # so it waits in setup afterwards instead of rejoining by itself
    grade(sim, 1)
    sim.menu()
    sim.menu_pick(UP_ERASE)
    sim.wait_log("key 3 in menu")
    sim.key(3)                           # Erase
    sim.wait_log("erasing everything")
    sim.wait_log("restarting")
    sim.wait_state("portal", True)       # a fresh device: Wi-Fi setup
    settings = json.loads((tmp_path / "sim" / "settings.json").read_text())
    assert "token" not in settings and "ssid" not in settings and "pass" not in settings
    assert not any((tmp_path / "sim" / "fs").iterdir())


def test_a_brownout_goes_to_charge_me_without_wifi(sim):
    mark = sim.mark()
    sim.control(brownout=True)           # the battery sagged under a Wi-Fi burst and reset the board
    sim.wait_log("charge me: brownout")
    sim.wait_state("asleep", True)
    assert not sim.logged("wifi connected", since=mark)


def test_a_weak_battery_keeps_reviewing_but_doesnt_sync(sim):
    mark = sim.mark()
    sim.control(battery=25)              # about 3.5 V in the simulator: under the Wi-Fi limit, over the cutoff
    grade(sim, 1)
    sim.menu()
    sim.key(2, then=0.4)                 # Sync now
    sim.key(3)
    sim.wait_log("no wi-fi until it's charged")
    assert not sim.logged("sync failed", since=mark)   # a weak battery isn't a server failure


def _firmware_dir(version: str, good_hash: bool = True):
    def make(tmp_path):
        d = tmp_path / "firmware"
        d.mkdir()
        image = os.urandom(150_000)
        (d / f"rekadeck-{version}.bin").write_bytes(image)
        sha = hashlib.sha256(image).hexdigest()
        (d / "manifest.json").write_text(json.dumps({"releases": [{
            "version": version, "file": f"rekadeck-{version}.bin", "size": len(image),
            "sha256": sha if good_hash else "0" * 64, "channel": "stable"}]}))
        return str(d)
    return make


@pytest.mark.server_env(REKASIM_FIRMWARE_DIR=_firmware_dir("9.9.9"))
def test_an_offered_firmware_installs_at_sleep_and_restarts(sim):
    if not sim.logged("firmware 9.9.9 is available"):
        sim.wait_log("firmware 9.9.9 is available", timeout=10)
    sim.menu()
    sim.menu_pick(UP_SLEEP)
    sim.wait_log("installing firmware 9.9.9")
    sim.wait_log("sim: firmware 9.9.9 written")
    sim.wait_log("restarting")
    assert sim.state()["installed_fw"] == "9.9.9"


@pytest.mark.server_env(REKASIM_FIRMWARE_DIR=_firmware_dir("9.9.9", good_hash=False))
def test_a_release_with_a_wrong_hash_is_never_offered(sim):
    time.sleep(1)
    assert not sim.logged("is available")


# ------------------------------------------------------------------ picture cards
ONLY_PICTURES = {"REKASIM_ONLY": "o"}   # the mock's occluded diagram, five cards on one picture


@pytest.mark.server_env(**ONLY_PICTURES)
def test_one_diagram_downloads_once_for_all_its_cards(sim):
    assert sim.logged("5 cards, 2 pictures")   # the picture and its bigger version
    sim.settle()
    sim.key(3)
    sim.settle()
    assert sim.refreshes()[-1]["why"] == "reveal answer"
    assert sim.refreshes()[-1]["mode"] == "partial"


@pytest.mark.server_env(**ONLY_PICTURES)
def test_holding_key_2_shows_the_bigger_picture(sim):
    sim.settle()
    before = sim.screen()
    sim.key(2, hold_ms=1000)
    sim.settle()
    assert sim.refreshes()[-1]["why"] == "bigger picture"
    sim.key(4)
    sim.settle()
    assert sim.refreshes()[-1]["why"] == "back from the picture"
    assert sim.screen() == before
    sim.key(2)                           # a tap still shows the answer
    sim.settle()
    assert sim.refreshes()[-1]["why"] == "reveal answer"


@pytest.mark.server_env(**ONLY_PICTURES)
def test_the_picture_check_turns_greys_on_and_the_next_sync_redraws(sim):
    sim.menu()
    sim.settle()
    for _ in range(3):
        sim.key(2, then=0.4)             # down to Hardware check
    sim.key(3)
    sim.settle()
    sim.key(1)                           # Pictures
    sim.settle()
    assert sim.refreshes()[-1]["mode"] == "grey"
    sim.key(3)                           # four greys
    sim.settle()
    assert sim.refreshes()[-1]["mode"] == "window"
    sim.key(3)                           # they held
    sim.settle()
    sim.key(2)                           # shading 2
    sim.settle()
    sim.wait_log("check: pictures, greys 1, tone 2")
    sim.key(4)                           # Done, back on the menu
    sim.settle()
    for _ in range(2):
        sim.key(1, then=0.4)             # up to Sync now: the batch was drawn for a black and white panel
    sim.key(3)
    sim.wait_log("batch is stale")
    sim.wait_log("new batch ready")
    time.sleep(1)                        # the menu comes back
    sim.settle()
    sim.key(4)                           # Back: the first card of the new batch
    time.sleep(0.5)
    sim.settle()
    assert sim.refreshes()[-1]["mode"] == "grey"
    assert len(sim.screen(low=True)) == 96000
    sim.key(3)
    sim.settle()
    assert sim.refreshes()[-1]["mode"] == "window"   # the answer comes up beside the greys
    assert len(sim.screen(low=True)) == 96000        # which are still there


def _save_screen(sim, name: str) -> None:
    """With SIM_SHOTS=<dir>, what's on the panel goes to <dir>/<name>.pgm, to look at without a board."""
    out = os.environ.get("SIM_SHOTS")
    if not out:
        return
    raw = sim.screen(low=True)
    hi, lo = raw[:48000], raw[48000:] or raw[:48000]   # black and white: both planes the same
    shade = (255, 170, 85, 0)
    px = bytes(shade[((hi[i >> 3] >> (7 - (i & 7))) & 1) * 2 + ((lo[i >> 3] >> (7 - (i & 7))) & 1)] for i in range(384000))
    with open(os.path.join(out, name + ".pgm"), "wb") as f:
        f.write(b"P5\n800 480\n255\n" + px)


@pytest.mark.server_env(REKASIM_LOCK="side")
def test_the_lock_picture_comes_down_on_the_way_to_sleep(sim):
    assert sim.logged("checked in")
    sim.menu()
    sim.menu_pick(UP_SLEEP)
    sim.wait_log("lock picture")
    sim.wait_log("deep sleep, timer set for")
    last = sim.refreshes()[-1]
    assert last["why"] == "lock screen" and last["mode"] != "grey"   # a black and white panel: dots
    _save_screen(sim, "sim_lock_side")


@pytest.mark.server_env(REKASIM_LOCK="badge", **ONLY_PICTURES)
def test_a_lock_picture_in_greys_goes_up_with_a_grey_refresh(sim):
    sim.menu()
    sim.settle()
    for _ in range(3):
        sim.key(2, then=0.4)             # down to Hardware check
    sim.key(3)
    sim.settle()
    sim.key(1)                           # Pictures
    sim.settle()
    sim.key(3)                           # four greys
    sim.settle()
    sim.key(3)                           # they held
    sim.settle()
    sim.key(2)                           # shading 2
    sim.settle()
    sim.wait_log("check: pictures, greys 1, tone 2")
    sim.key(4)                           # Done, back on the menu
    sim.settle()
    for _ in range(2):
        sim.key(1, then=0.4)             # up to Sync now: its check-in offers the picture in greys
    sim.key(3)
    sim.wait_log("new batch ready")
    time.sleep(1)                        # the menu comes back
    sim.settle()
    sim.key(4)                           # Back to cards, then a fresh menu for Sleep now
    sim.settle()
    sim.menu()
    # The menu over greys is a slow refresh, and the chord's keys were let go during it: give the device a moment to
    # see them go, or the next tap of key 1 reads as the chord's key 1 still down
    sim.settle()
    time.sleep(0.3)
    sim.menu_pick(UP_SLEEP)
    sim.wait_log("lock picture")
    sim.wait_log("deep sleep, timer set for")
    last = sim.refreshes()[-1]
    assert last["why"] == "lock screen" and last["mode"] == "grey"
    assert len(sim.screen(low=True)) == 96000
    _save_screen(sim, "sim_lock_badge_grey")
