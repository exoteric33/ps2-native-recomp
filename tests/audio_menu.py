"""The quick menu's Sound page, without a game, a visible window or a sound.

    python tests/audio_menu.py <ps2audiomenutest> [<folder for pictures>]

Runs the checks of tests/audio_menu_test.cpp, then the window's own code under SDL's dummy screen: with SDL's dummy sound device for the
device switch, and with SDL's disk driver, whose file is what the device was handed, for the volume."""
import array
import math
import os
import pathlib
import subprocess
import sys
import tempfile

exe = os.path.abspath(sys.argv[1])
failed = checks = 0
DEVICE = "System audio output device"  # the one device SDL's dummy driver has
MIC = "System audio capture device"  # and its one microphone, which can be open once and hears silence
START = "# mine\nlook = sharp\n"


def check(ok, what, more=""):
    global failed, checks
    checks += 1
    if not ok:
        failed += 1
        print("  FAIL", what, more)


def window(keys, commands, driver="dummy", **more):
    """open_window() with this keys.ini and these commands: the log and the keys.ini after it"""
    with tempfile.TemporaryDirectory() as folder:
        path = pathlib.Path(folder, "keys.ini")
        path.write_text(keys, encoding="utf-8", newline="\n")
        raw = pathlib.Path(folder, "sound.raw")
        env = {k: v for k, v in os.environ.items() if not k.startswith(("PS2_", "SDL_"))}
        env.update({"SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": driver, "SDL_DISKAUDIOFILE": str(raw), "PS2_KEYS": str(path), "PS2_PAD_NO_HARDWARE": "1", **more})
        run = subprocess.run([exe, "window", *commands.split()], env=env, cwd=folder, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
        check(run.returncode == 0 and "> end" in run.stderr, "the window part ends", f"exit code {run.returncode}: {run.stderr[-300:]}")
        check("SLOW" not in run.stderr, "nothing holds the window for half a second")
        samples = array.array("h")
        if raw.exists():
            samples.frombytes(raw.read_bytes()[: raw.stat().st_size // 4 * 4])
        return run.stderr, path.read_text(encoding="utf-8"), samples


def tones(samples):
    """the tones in the sound: (loudest sample, length in ms) of every stretch between 20 ms of silence"""
    found, peak, start, quiet = [], 0, None, 0
    for i in range(0, len(samples), 2):
        v = max(abs(samples[i]), abs(samples[i + 1]))
        if v:
            start = i if start is None else start
            peak, quiet = max(peak, v), 0
        elif start is not None:
            quiet += 1
            if quiet > 960:
                found.append((peak, (i - start) / 96.0 - 20))
                peak, start, quiet = 0, None, 0
    return found


plain = subprocess.run([exe], capture_output=True, text=True, env={**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"})
print(plain.stdout.strip())
check(plain.returncode == 0, "the checks without a window")

to_sound = "key:F1 key:Up key:Up key:Up key:Up key:Return "  # from Resume: Quit, Change keys, Show keys, Sound

# nothing set: nothing written, nothing said
log, keys, _ = window(START, "wait:50 key:F1 key:F1")
check(keys == START, "opening and closing the menu writes nothing")
check("[mic]" not in log, "no microphone is opened or looked for", log)
check("volume" not in log and "system's default" not in log, "no word about the sound with the default settings")

# keyboard
log, keys, _ = window(START, to_sound + "key:Left held:Left held:Left key:Right key:Down key:Return key:Down key:Right key:Down key:Down key:Left key:Escape key:Escape")
check(keys == START + "volume = 90\nmute = on\nmute_in_background = on\nsound_when_slow = as_it_comes\n", "every row by keyboard", keys)
check("the quick menu closes (Esc)" in log, "Esc twice: back, then out")
# the same file again, as at the next start
log, after, _ = window(keys, to_sound + "key:Right key:Down key:Left key:Down key:Left key:Down key:Down key:Return")
check("volume 90%, muted, muted in the background" in log and "as it comes" in log.split("> ")[0], "a restart takes them", log[:600])
check(after == START + "volume = 95\nmute = off\nmute_in_background = off\nsound_when_slow = stretched\n", "and they go back", after)
# controller
log, keys, _ = window(START, "pad:guide " + "pad:dpup " * 4 + "pad:a pad:dpleft pad:dpleft pad:dpdown pad:a pad:b pad:b")
check(keys == START + "volume = 90\nmute = on\n", "by controller", keys)
check("the quick menu closes (Circle)" in log, "Circle twice: back, then out")
# mouse
log, keys, _ = window(START, to_sound + "bar:40 up drag:90 bar:30 drag:65 up drag:5 row:1 row:2 row:7")
check(keys == START + "volume = 65\nmute = on\nmute_in_background = on\n", "by mouse: the bar pressed, dragged, let go; rows clicked", keys)

# PS2_TEST_NO_WINDOW=1 leaves these out, for a PC somebody is working on.
# Windows: the window has the screen's own pixels, and a click hits its row after the screen's scale changed under the window (hidden, never shown)
if os.name == "nt" and os.environ.get("PS2_TEST_NO_WINDOW") != "1":
    for percent in (150, 200):
        log, keys, _ = window(START, to_sound + f"scale:{percent}:1", SDL_VIDEODRIVER="windows", PS2_WINDOW_HIDDEN="1")
        check(f"the window has {960 * percent // 100} x {720 * percent // 100} pixels" in log, f"a screen at {percent} %: the screen's own pixels", log[-400:])
        check("SDL says 960 x 720 points" in log, f"a screen at {percent} %: the size in points stays (F11 and back restores it)", log[-400:])
        check(keys == START + "mute = on\n", f"a screen at {percent} %: the click hits its row", keys)
    for percent in (100, 150):
        log, keys, _ = window(START, to_sound + f"finger:{percent}:1", SDL_VIDEODRIVER="windows", PS2_WINDOW_HIDDEN="1")
        check(keys == START + "mute = on\n", f"a screen at {percent} %: a finger hits its row, wherever the mouse's pointer is", keys + log[-300:])

# the device
gone = START + "sound_device = Gone Headset\n"
log, keys, _ = window(gone, "wait:50 " + to_sound + "key:Escape")
check("(Gone Headset) is not there: the system's default plays" in log and keys == gone, "a saved device that is missing: the default plays, the name stays", log[:500])
log, keys, _ = window(START, to_sound + "key:Down key:Down key:Down key:Right held:Right wait:50 key:Right key:Left")
check(keys == START + f"sound_device = {DEVICE}\n", "chosen in the menu", keys)
check(log.count("[audio] the sound now plays on") == 3, "a switch for each press, none for a held key", log)
chosen = START + f"sound_device = {DEVICE}\n"
for menu in ("", to_sound):
    log, keys, _ = window(chosen, f"wait:50 {menu} removed wait:100 added wait:100 added removed removed wait:50")
    lines = [line for line in log.splitlines() if "now plays on" in line or "is gone" in line]
    check(f"sound device {DEVICE} (dummy)" in log, "the saved device plays from the start")
    check([("gone" if "is gone" in line else "default" if "default" in line else "chosen") for line in lines] == ["gone", "default", "chosen", "gone", "default", "gone", "default"],
          "unplugged: the default; plugged in again: the chosen one" + (" (menu open)" if menu else ""), str(lines))
    check(keys == chosen, "the choice stays in keys.ini")

# switches of the environment win
log, keys, _ = window(START, to_sound + "key:Up " * 4 + "key:Return key:Up key:Right", PS2_AUDIO_STRETCH="0", SDL_AUDIO_DEVICE_NAME=DEVICE)
check(keys == START, "PS2_AUDIO_STRETCH and SDL_AUDIO_DEVICE_NAME: the rows change nothing", keys)
check("stretching is off" in log, "PS2_AUDIO_STRETCH=0 counts")
log, _, _ = window(START + "sound_when_slow = as_it_comes\n", "wait:20", PS2_AUDIO_STRETCH="1")
check("stretching is off" not in log, "PS2_AUDIO_STRETCH=1 wins over keys.ini")

# the microphones
to_mic = to_sound + "key:Up " * 3  # from Volume: Back, Microphone 2, Microphone 1


def heard_of(log):
    """what happened to the microphones and the converter, in order"""
    words = {f"player 1: {MIC}, ": "one", f"player 2: {MIC}, ": "two", "player 1: default, ": "one default", "player 2: default, ": "two default",
             "is gone": "gone", "cannot open": "refused", "is not there": "missing", "converter: in": "in", "converter: out": "out"}
    return [next(short for word, short in words.items() if word in line) for line in log.splitlines() if any(word in line for word in words)]


log, keys, _ = window(START, to_mic + "frame key:Right held:Right frame key:Right frame key:Right frame key:Escape key:Escape")
check(keys == START + "microphone1 = off\n", "microphone 1 by keyboard, once round", keys)
check(heard_of(log) == ["out", "one default", "in", "one", "in", "out"], "default, the device, off: the converter goes in and comes out", log)
mine = START + f"microphone1 = {MIC}\n"
log, keys, _ = window(START, to_sound + "row:5 row:5 row:6 frame")
check(keys == mine + "microphone2 = channel2\n", "by mouse, and channel 2 for player 2", keys)
log, keys, _ = window(keys, "frame " + to_mic + "wait:200 key:Left frame key:Down key:Left frame")
check(heard_of(log.split("> ")[0]) == ["one"] and heard_of(log) == ["one", "in", "one default", "in", "in"], "a restart opens the chosen one before the game starts", log)
check(keys == START + "microphone1 = default\nmicrophone2 = off\n", "and both can be changed again", keys)
log, keys, _ = window(START, to_sound + "row:6 frame")
check(keys == START + "microphone2 = channel2\n" and heard_of(log) == ["out"], "channel 2 with microphone 1 off: nothing is opened, no converter", keys + log)
log, keys, _ = window(mine, to_sound + "row:6 row:6 frame")
check("microphone2 = default" in keys and heard_of(log) == ["one", "refused", "in"], "one that does not open: the other goes on", log)
gone = START + "microphone1 = Gone Mic\n"
log, keys, _ = window(gone, "frame " + to_mic + "wait:50 micback wait:50")
check(heard_of(log) == ["missing", "in"] and keys == gone, "a saved microphone that is missing: no other one is opened, the name stays", log)
for menu in ("", to_mic):
    log, keys, _ = window(mine, f"{menu} micgone wait:100 frame micback wait:100 frame")
    check(heard_of(log) == ["one", "gone", "in", "one", "in"] and keys == mine, "unplugged and plugged in again" + (" (menu open)" if menu else ""), log)
log, keys, _ = window(gone, to_mic + "key:Right key:Down key:Right frame", PS2_MIC1="audio capture")
check(heard_of(log) == ["one", "in"] and keys == gone, "PS2_MIC1 wins over keys.ini, and both rows change nothing", keys + log)
log, keys, _ = window(mine, to_mic + "key:Right frame", PS2_MIC1="0")
check(heard_of(log) == ["out"] and keys == mine, "PS2_MIC1=0: off, whatever keys.ini says", keys + log)
# SingStar's own converter (saved, and not plugged in: SDL's dummy driver has no such name) brings channel 2 along, without a line in keys.ini
SONY = "Sony SingStar USBMIC Analog Stereo"
sony = START + f"microphone1 = {SONY}\n"


def chosen_of(log):
    return [line[6:].strip() for line in log.splitlines() if line.startswith("mics: ")]


log, keys, _ = window(sony, "mics " + to_mic + "key:Right mics key:Left key:Left mics")
check(chosen_of(log) == [f"{SONY} | channel2", "default |", f"{MIC} |"] and keys == START + f"microphone1 = {MIC}\n", "another microphone 1 takes it back, and it was never written", keys + log)
check(log.count("microphone 2 by itself: off") == 1, "the log says so once", log)
log, keys, _ = window(sony, to_sound + "row:6 mics")
check(chosen_of(log) == [f"{SONY} | default"] and keys == sony + "microphone2 = default\n", "the row goes on from channel 2", keys + log)
log, keys, _ = window(sony, to_mic + "key:Down key:Left key:Left key:Right mics key:Up key:Right mics")
check(chosen_of(log) == [f"{SONY} |", "default |"] and keys == START + "microphone1 = default\nmicrophone2 = off\n", "the player's off stays off", keys + log)
for two in ("off", "channel2", "default"):
    log, keys, _ = window(sony + f"microphone2 = {two}\n", "mics " + to_mic + "key:Right mics")
    now = "" if two == "off" else two
    check(chosen_of(log) == [f"{SONY} | {now}".strip(), f"default | {now}".strip()] and f"microphone2 = {two}\n" in keys, f"the player's {two} stays", keys + log)
log, keys, _ = window(sony, "netplay mics")
check(chosen_of(log) == ["|"], "nothing by itself in a netplay session", log)
log, keys, _ = window(mine, "netplay wait:50 key:F1 frame")
check(heard_of(log) == ["out"] and "stay off in this session" in log and "quick menu opens" not in log and keys == mine, "netplay: no microphone of keys.ini, no menu", log)

# Who hears what. SDL's disk driver reads its microphone from a file: channel 1 is loud up to 3000, channel 2 up to 12000.
with tempfile.TemporaryDirectory() as folder:
    voice = pathlib.Path(folder, "voice.raw")
    voice.write_bytes(array.array("h", [int(top * math.sin(i * 0.05)) for i in range(48000 * 8) for top in (3000, 12000)]).tobytes())
    for lines, env, wanted in [
        ("", {}, "0 0, bars 0 0"),
        (f"microphone1 = {MIC}", {}, "3000 0, bars 6 0"),
        ("microphone1 = default\nmicrophone2 = channel2", {}, "3000 12000, bars 6 9"),
        ("microphone2 = channel2", {}, "0 0, bars 0 0"),
        ("microphone2 = default", {}, "0 3000, bars 0 6"),
        (f"microphone1 = {MIC}\nmicrophone2 = default", {}, "3000 3000, bars 6 6"),
        ("microphone1 = default\nmicrophone2 = Gone Mic", {}, "3000 12000, bars 6 0"),  # as with the switches
        ("", {"PS2_MIC1": "default"}, "3000 12000, bars 6 0"),
        ("microphone1 = default", {"PS2_MIC2": "capture"}, "0 3000, bars 0 6"),
    ]:
        log, _, _ = window(START + lines + "\n", "wait:300 hear", driver="disk", SDL_DISKAUDIOFILEIN=str(voice), **env)
        said = [line[7:] for line in log.splitlines() if line.startswith("heard: ")]
        near = len(said) == 1 and [round(int(w) / 100) * 100 for w in said[0].split(",")[0].split()] == [int(w) for w in wanted.split(",")[0].split()]
        check(near and said[0].split(",")[1] == wanted.split(",")[1], f"{lines!r} {env}: {wanted}", str(said))

# what the device is handed (a tone for every change; the game's sound is not there): 100 %, 40 %, muted, 40 % again; then with "mute in the
# background" in front (40 %), behind another window (nothing), in front again (40 %)
log, _, sound = window(START, "wait:200 " + to_sound + "key:Right wait:400 bar:40 up wait:400 row:1 bar:40 up wait:400 row:1 wait:400 row:2 bar:40 up wait:400 away bar:40 up wait:400 front wait:50 bar:40 wait:400", driver="disk")
heard = tones(sound)
soft = 3500 * 0.4 ** (5 / 3)
print("tones:", [(p, round(ms)) for p, ms in heard])
check(len(heard) == 5 and abs(heard[0][0] - 3500) < 5 and all(abs(p - soft) < 5 for p, _ in heard[1:]), f"3500 at 100 %, {soft:.0f} at 40 %, nothing when muted")
# a held key and a drag: one tone that goes on, no step in it larger than its own wave and the ramp make
log, _, sound = window(START, "wait:200 " + to_sound + "held:Left wait:30 " * 1 + "held:Left wait:35 " * 12 + "bar:80 drag:85 wait:20 drag:90 wait:20 drag:95 wait:300 bar:60 wait:60 row:1 wait:200", driver="disk")
steps = max(abs(sound[i + 2] - sound[i]) for i in range(0, len(sound) - 2, 2)) if sound else 0
limit = 3500 * 2 * math.pi * 660 / 48000 + 2 * 3500 / 240 + 3500 / 480 + 2
print("held key and drag:", [(p, round(ms)) for p, ms in tones(sound)], f"largest step {steps}, allowed {limit:.0f}")
check(0 < steps <= limit, "no click")

if len(sys.argv) > 2:
    from PIL import Image

    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    subprocess.run([exe, "pictures", str(out)], check=True)
    for ppm in out.glob("*.ppm"):
        Image.open(ppm).save(ppm.with_suffix(".png"))
        ppm.unlink()

print(f"audio menu: {checks} checks, {failed} failed")
sys.exit(1 if failed else 0)
