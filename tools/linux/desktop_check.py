#!/usr/bin/env python3
"""Checks the C half of `desktop_*` on Linux (pkg/zrowui_ui/c/linux_*.c) on its own: files, loop, watches, clipboards, a window.

    python3 tools/linux/desktop_check.py          # without a compositor: files, boards of the app's own, and that the rest says "not here"
    WAYLAND_DISPLAY=wayland-1 python3 ...         # with one (sway or weston, headless will do): everything

It works in a folder of its own, also for HOME, and needs gcc."""
import atexit, ctypes as C, os, shutil, signal, subprocess, sys, tempfile, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "pkg/zrowui_ui/c")
tmp = tempfile.mkdtemp(prefix="zrowui-desktop-check-")
atexit.register(shutil.rmtree, tmp, True)
os.environ.update(HOME=tmp, XDG_DATA_HOME=tmp + "/data", XDG_CACHE_HOME=tmp + "/cache")
done = 0


def check(ok, what):
    global done
    if not ok:
        sys.exit(f"FAILED: {what}")
    done += 1


def build():
    out = tmp + "/desktop.so"
    names = ["host_linux", "linux_input", "linux_frame", "linux_desktop", "linux_windows", "ui_host_shim"]
    subprocess.run(["gcc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", "-o", out, "-I", SRC, "-I", ROOT + "/pkg/host/c",
                    *[f"{SRC}/{n}.c" for n in names], ROOT + "/pkg/host/c/zh_core.c", ROOT + "/pkg/host/c/zh_motion.c", ROOT + "/pkg/host/c/zh_cpu_boot.c", "-ldl", "-lm", "-lpthread"], check=True)
    lib = C.CDLL(out)
    u64, u32, i32, p = C.c_uint64, C.c_uint32, C.c_int32, C.c_void_p
    for name, res, args in [
        ("zui_macos_host_create", u64, []), ("zui_macos_host_ptr", u64, [u64]), ("zui_macos_host_set_text_active", None, [u64, i32]),
        ("zui_macos_host_poll", i32, [u64, p, C.c_size_t, p, C.c_size_t, p, p, C.c_size_t, p]),
        ("zh_set_app_id", None, [C.c_char_p, C.c_size_t]), ("zlx_app_id", None, [p, C.c_size_t]), ("zlx_desktop_info", i32, [u32, p, C.c_size_t]),
        ("zlx_input_files", p, [C.c_char_p, C.c_size_t, p, p]),
        ("zui_lx_trash", i32, [C.c_char_p, C.c_size_t, p, C.c_size_t, p]), ("zui_lx_reveal", i32, [C.c_char_p, C.c_size_t]),
        ("zui_lx_open", i32, [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]),
        ("zui_lx_board_open", u64, [u32]), ("zui_lx_board_close", None, [u64]), ("zui_lx_board_write", C.c_int64, [u64, C.c_char_p, C.c_size_t]),
        ("zui_lx_board_read", u64, [u64, u32, p]), ("zui_lx_board_take", None, [u64, p, C.c_size_t]),
        ("zui_lx_loop_begin", i32, [u64] * 5 + [u32] * 2), ("zui_lx_loop_step", i32, [u32, p, p]), ("zui_lx_loop_end", i32, [p, C.c_size_t]),
        ("zui_lx_wake", i32, []), ("zui_lx_watch_fd", i32, [u32, i32, u32]), ("zui_lx_watch_proc", i32, [u32, i32]), ("zui_lx_watch_arm", i32, [u32]),
        ("zui_lx_watch_take", i32, [u32]), ("zui_lx_watch_cancel", i32, [u32]), ("zui_lx_watch_ready", u64, []),
        ("zui_lx_win_open", i32, [p, C.c_size_t, p, C.c_size_t, C.c_char_p, C.c_size_t, u64, p, p]), ("zui_lx_win_destroy", None, [u64]),
        ("zui_lx_win_show", None, [u64]), ("zui_lx_win_hide", None, [u64]), ("zui_lx_win_facts", i32, [u64, p, C.c_size_t, p, C.c_size_t]),
        ("zui_lx_win_apply", None, [u64, p, C.c_size_t, p, C.c_size_t, C.c_char_p, C.c_size_t, u32]),
        ("zui_lx_win_synth", i32, [u64, p, C.c_size_t, p, C.c_size_t, C.c_char_p, C.c_size_t]), ("zui_lx_win_automation", None, [u64, u32]),
        ("zui_lx_win_command", i32, [u64, u32, u32]), ("zh_native", u64, [u32]), ("zh_open", i32, [C.c_char_p, C.c_size_t] + [u32] * 4 + [u64]), ("zh_show", None, [u32]),
        ("zh_close", None, [u32]), ("zh_wait", i32, [u32]), ("zh_cpu_boot_present", i32, [u32, u32, p, C.c_size_t, u64, u32, p, C.c_size_t] + [p, C.c_size_t, u32, u32] * 2),
        ("zui_lx_win_ask_close", i32, [u64]), ("zui_lx_displays", u32, [p, C.c_size_t]),
    ]:
        f = getattr(lib, name)
        f.restype, f.argtypes = res, args
    return lib


lib = build()


def items(data):
    out = []
    while data:
        n = int.from_bytes(data[4:8], "little")
        out.append(data[8:8 + n])
        data = data[8 + n:]
    return out


def files_of(text):
    n, count = C.c_size_t(), C.c_uint32()
    at = lib.zlx_input_files(text, len(text), C.byref(n), C.byref(count))
    got = items(C.string_at(at, n.value))
    check(len(got) == count.value, f"the count of {text!r}")
    return got


check(files_of(b"file:///a%20b\r\nfile:///c\r\n") == [b"/a b", b"/c"], "two files, one with a space")
check(files_of(b"# a remark\r\nfile://localhost/x\r\nfile://other/y\r\nhttps://z/w") == [b"/x"], "files of another machine and addresses are left out")
check(files_of(b"file:///bad%zz\nfile:///nul%00x\nfile:///cut%4") == [], "what cannot be read is left out")
check(files_of(b"") == [], "nothing")
check(files_of("file:///%D1%84".encode()) == ["/ф".encode()], "letters that are no ASCII")


def app_id():
    out = C.create_string_buffer(256)
    lib.zlx_app_id(out, 256)
    told = C.create_string_buffer(4096)
    n = lib.zlx_desktop_info(4, told, 4096)
    check(told.raw[:n] == out.value, "the app is told the id its windows have")
    return out.value


program = os.path.basename(os.readlink("/proc/self/exe")).encode()
check(app_id() == program, "without an id it is the file name of the program")
for given, n, want in [
    (b"org.example.Notes", 17, b"org.example.Notes"),
    (b"x" * 255, 255, b"x" * 255),
    (b"x" * 256, 256, program),
    (b"a\0b", 3, program),
    (b"org/example", 11, program),
    (b"a\nb", 3, program),
    (b"a\x1fb", 3, program),
    (b"a\x7fb", 3, program),
    (None, 1, program),
    (b"", 0, program),
]:
    lib.zh_set_app_id(given, n)
    check(app_id() == want, f"the id {given!r}")


def trash(path):
    out, n = C.create_string_buffer(8192), C.c_uint64()
    raw = os.fsencode(path)
    rc = lib.zui_lx_trash(raw, len(raw), out, 8192, C.byref(n))
    return rc, os.fsdecode(out.raw[:n.value])


for i in range(2):
    with open(tmp + "/note ü.txt", "w") as f:
        f.write(f"text {i}")
    rc, now = trash(tmp + "/note ü.txt")
    check(rc == 0 and open(now).read() == f"text {i}" and not os.path.exists(tmp + "/note ü.txt"), "a file goes to the trash whole")
    note = open(f"{tmp}/data/Trash/info/{os.path.basename(now)}.trashinfo").read()
    check(note.startswith("[Trash Info]\nPath=" + tmp + "/note%20%C3%BC.txt\nDeletionDate=20"), "its note tells where it was: " + note)
check(sorted(os.listdir(tmp + "/data/Trash/files")) == ["note ü.txt", "note ü.txt.2"], "the second of a name does not cover the first")
os.makedirs(tmp + "/folder/in")
check(trash(tmp + "/folder/")[0] == 0 and os.path.isdir(tmp + "/data/Trash/files/folder/in"), "a folder with what is in it")
os.symlink("/etc/hostname", tmp + "/link")
check(trash(tmp + "/link")[0] == 0 and os.path.lexists("/etc/hostname"), "a link, and not what it points to")
check(trash(tmp + "/nothing")[0] == 7 and trash("relative")[0] == 1, "no such file, and a path that is not whole")
check(lib.zui_lx_reveal(b"/no/such/file", 13) == 7, "a file that is not there is not shown")
check(lib.zui_lx_open(b"--version", 9, b"", 0) != 0, "an argument is not taken for a file")


def read(board, kind=0):
    taken = C.c_uint64()
    n = lib.zui_lx_board_read(board, kind, C.byref(taken))
    out = C.create_string_buffer(n + 1)
    lib.zui_lx_board_take(taken, out, n)
    return out.raw[:n]


own = lib.zui_lx_board_open(1)
check(own > 1 and read(own) == b"", "a board of the app's own is empty at first")
check(lib.zui_lx_board_write(own, b"a\0b", 3) == 1 and read(own) == b"a\0b" and lib.zui_lx_board_write(own, b"c", 1) == 2, "it keeps what was written")
check(read(own, 1) == b"" and read(own, 2) == b"", "it has no files and no picture")
lib.zui_lx_board_close(own)

events, woke = C.c_uint32(), C.c_uint32()


token, answer = C.c_uint32(), C.c_uint32()
check(lib.zui_lx_notify_answer(C.byref(token), C.byref(answer)) == 0, "nobody asked for notifications")
there = lib.zui_lx_notifies()
check(lib.zui_lx_notify_ask(7) == 0 and lib.zui_lx_notify_answer(C.byref(token), C.byref(answer)) == 1, "the question is answered")
check((token.value, answer.value) == (7, 2 if there else 1), "with its token, and yes only where a service shows them")
check(lib.zui_lx_notify_answer(C.byref(token), C.byref(answer)) == 0, "once")

def step(ms):
    return lib.zui_lx_loop_step(ms, C.byref(events), C.byref(woke))


check(lib.zui_lx_wake() == -1 and step(0) == -3, "no loop, nobody to wake")
if not os.environ.get("WAYLAND_DISPLAY"):
    check(lib.zui_lx_loop_begin(0, 0, 0, 0, 0, 0, 0) == -3, "without a compositor the loop says that it is not here")
    check(lib.zui_lx_board_open(0) == 0, "and there is no clipboard")
    print(f"ok: {done} checks, without a compositor")
    sys.exit(0)

check(lib.zui_lx_loop_begin(0, 0, 0, 0, 0, 1, 0) == 0 and lib.zui_lx_loop_begin(0, 0, 0, 0, 0, 0, 0) == -2, "one loop at a time")
from_thread = []
t = threading.Thread(target=lambda: from_thread.append(step(0)))
t.start(); t.join()
check(from_thread == [-1], "a turn from another thread is refused")

while step(50) == 0 and events.value:
    pass
t0 = time.monotonic()
threading.Timer(0.05, lib.zui_lx_wake).start()
while step(3000) == 0 and not woke.value:
    pass
check(woke.value == 1 and time.monotonic() - t0 < 1.0, "a wake from a thread ends the sleep")

r, w = os.pipe()
check(lib.zui_lx_watch_fd(3, r, 0) == 0 and lib.zui_lx_watch_fd(3, r, 0) == -3 and lib.zui_lx_watch_fd(64, r, 0) == -4, "a slot is taken once")
check(step(0) == 0 and lib.zui_lx_watch_ready() == 0, "nothing to read yet")
os.write(w, b"x")
check(step(1000) == 0 and woke.value and lib.zui_lx_watch_ready() == 1 << 3 and lib.zui_lx_watch_take(3) == 1 and lib.zui_lx_watch_take(3) == 0, "it tells once")
check(step(0) == 0 and lib.zui_lx_watch_ready() == 0, "and is still until it is armed")
check(lib.zui_lx_watch_arm(3) == 0 and step(1000) == 0 and lib.zui_lx_watch_ready() == 1 << 3, "armed, it tells again")
check(lib.zui_lx_watch_cancel(3) == 0 and lib.zui_lx_watch_ready() == 0 and lib.zui_lx_watch_cancel(3) == -6 and lib.zui_lx_watch_arm(3) == -6, "let go of")

child = subprocess.Popen(["sleep", "0.2"])
check(lib.zui_lx_watch_proc(0, child.pid) == 0 and lib.zui_lx_watch_proc(1, -5) == -4, "a process")
t0 = time.monotonic()
while time.monotonic() - t0 < 3 and not lib.zui_lx_watch_ready():
    step(1000)
check(lib.zui_lx_watch_take(0) == 1 and child.wait() == 0, "its end is told, and it is left to its parent to collect")

size = (C.c_float * 6)(640, 400, 320, 200, 0, 0)
words = (C.c_uint32 * 4)(15, 0x202020, 1, 0)
host = lib.zui_macos_host_create()
wid, surface = C.c_uint64(), C.c_uint64()


def open_win():
    return lib.zui_lx_win_open(size, 6, words, 4, b"check", 5, lib.zui_macos_host_ptr(host), C.byref(wid), C.byref(surface))


def facts(i=None):
    out, sz = (C.c_uint32 * 5)(), (C.c_float * 3)()
    return (list(out), list(sz)) if lib.zui_lx_win_facts(wid if i is None else i, out, 5, sz, 3) else None


def polled():
    u, f, ts, chars, n, out = (C.c_uint32 * 8)(), (C.c_float * 4)(), C.c_uint64(), C.create_string_buffer(16), C.c_uint32(), []
    while (k := lib.zui_macos_host_poll(host, u, 8, f, 4, C.byref(ts), chars, 16, C.byref(n))):
        out.append((k, list(u), chars.raw[:n.value].decode()))
    return out


words[0] = 64
check(open_win() == -2, "a panel is not here")
words[0] = 15
check(open_win() == 0 and surface.value, "a window")
first = wid.value
out, sz = facts()
check(out[0] == round(sz[0] * sz[2]) and out[1] == round(sz[1] * sz[2]) and out[4] == 0, "pixels are points times the scale; it is not to be seen before it is shown")
check(facts(first + (1 << 32)) is None and facts(first ^ 1) is None, "another id is no window")
polled()
key = (C.c_uint32 * 5)(5, 0, 0, 30, 0)
at = (C.c_float * 2)(10, 20)
check(lib.zui_lx_win_synth(wid, key, 5, at, 2, b"a", 1) == 0, "a key that a script presses")
seen = polled()
check(any(c == "a" for _, _, c in seen), f"comes to the app: {seen}")
lib.zui_lx_win_automation(wid, 0)
check(lib.zui_lx_win_synth(wid, key, 5, at, 2, b"a", 1) == -2 and not polled(), "but only where scripts are let in")
lib.zui_lx_win_show(wid)
step(20)
check(facts()[0][4] == 1, "shown")
lib.zui_lx_win_hide(wid)
check(facts()[0][4] == 0, "hidden")
lib.zui_lx_win_show(wid)
second_host, first_wid = lib.zui_macos_host_create(), wid.value
check(open_win() == 0 and wid.value != first_wid and facts(first_wid) and facts(), "two windows at once")
lib.zui_lx_win_destroy(wid)
check(facts() is None and facts(first_wid), "one goes, the other stays")
lib.zui_lx_win_destroy(first_wid)
for _ in range(3):
    check(step(5) == 0, "the loop goes on without a window")
rows = (C.c_float * 96)()
n = lib.zui_lx_displays(rows, 96)
check(n >= 1 and rows[3] > 0 and rows[4] > 0 and rows[5] >= 1, "the displays")
os.kill(os.getpid(), signal.SIGTERM)
check(step(1000) == 1 and step(0) == 1, "SIGTERM ends the loop and not the process")
counts = (C.c_uint32 * 3)()
check(lib.zui_lx_loop_end(counts, 3) == 0 and counts[1] >= 1 and lib.zui_lx_wake() == -1, "the end")
check(lib.zui_lx_loop_begin(0, 0, 0, 0, 0, 0, 60) == 0, "and a new loop, with a time to live")
t0 = time.monotonic()
while (rc := step(5000)) == 0:
    pass
check(rc == 1 and 0.04 < time.monotonic() - t0 < 1.0, "which ends by itself")
lib.zui_lx_loop_end(counts, 3)

# A window of the host contract, which is what `run` and `run_windows` open.
win = lib.zh_open(b"hosted", 6, 640, 400, 0x202020, 0, 0)
check(win > 0, "a hosted window")
nid = lib.zh_native(win)
check(nid and facts(nid), "has a number that the functions for windows know it by")
KEY, FULL, ZOOMED = 1, 4, 16


def until(wanted, which):
    """Draws and waits until these flags of the window are as wanted."""
    t0 = time.monotonic()
    while time.monotonic() - t0 < 5:
        out, _ = facts(nid)
        lib.zh_cpu_boot_present(out[0], out[1], (C.c_float * 4)(0, 0, 0, 1), 4, 0, 0, None, 0, None, 0, 0, 0, None, 0, 0, 0)
        lib.zh_show(win)
        lib.zh_wait(50)
        if facts(nid)[0][2] & which == wanted:
            return True
    return False


check(until(KEY, KEY | FULL), "it has the keys, and is not in full screen")
small = facts(nid)[1]
for _ in range(2):
    check(lib.zui_lx_win_command(nid, 3, 1) == 0 and until(FULL, FULL), "full screen, and asked again it stays there")
check(facts(nid)[1][0] > small[0], "it is larger")
for _ in range(2):
    check(lib.zui_lx_win_command(nid, 3, 0) == 0 and until(0, FULL), "and back")
check(facts(nid)[1] == small, "to the size it had")
check(lib.zui_lx_win_command(nid, 2, 1) == 0 and until(ZOOMED, ZOOMED) and lib.zui_lx_win_command(nid, 2, 0) == 0 and until(0, ZOOMED), "zoomed and back")
check(lib.zui_lx_win_command(nid, 1, 0) == -2, "Wayland has no way back from minimized")
lib.zui_lx_win_destroy(nid)
lib.zui_lx_win_hide(nid)
check(facts(nid) and facts(nid)[0][4] == 1, "its life stays with the host")
lib.zh_close(win)
check(facts(nid) is None and lib.zh_native(win) == 0 and lib.zui_lx_win_command(nid, 3, 1) == -1, "closed, the number is that of no window")
print(f"ok: {done} checks, on {os.environ['WAYLAND_DISPLAY']}")
