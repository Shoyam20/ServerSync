# test_login_limit.py - login rate limiting (src/auth.cpp): after LOGIN_MAX_FAILS wrong passwords for one email within
# LOGIN_FAIL_WINDOW_SECONDS, that email is locked for LOGIN_LOCK_SECONDS (429 + Retry-After) before any DB query or password hash.
# Runs tests/login_limit_check.cpp (real login_page, real PBKDF2, fake database; no MySQL, no db.conf) against a copy of include/
# with short times (lock 2 s, window 4 s, at most 100 tracked emails). The real common.h is untouched.
#     python tests\test_login_limit.py
import os, re, shutil, subprocess, sys, tempfile
sys.stdout.reconfigure(encoding="utf-8", errors="replace")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASE = os.environ.get("MYSQL_DIR", r"C:\Program Files\MySQL\MySQL Server 8.0")
work = tempfile.mkdtemp(prefix="serversync_loginlimit_")
exe = os.path.join(work, "login_limit_check.exe")
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  | " + str(detail)[:300]))
    if not ok:
        fails += 1


def read(rel):
    return open(os.path.join(ROOT, rel), encoding="utf-8").read()


REAL = {"LOGIN_MAX_FAILS": 5, "LOGIN_FAIL_WINDOW_SECONDS": 900, "LOGIN_LOCK_SECONDS": 60, "LOGIN_TRACK_MAX": 10000}
TEST = {"LOGIN_FAIL_WINDOW_SECONDS": 4, "LOGIN_LOCK_SECONDS": 2, "LOGIN_TRACK_MAX": 100}
COMMON = read(r"include\common.h")
check("common.h: LOGIN_MAX_FAILS = 5, LOGIN_FAIL_WINDOW_SECONDS = 900, LOGIN_LOCK_SECONDS = 60, LOGIN_TRACK_MAX = 10000",
      all("const int %s = %d;" % kv in COMMON for kv in REAL.items()))

AUTH = read(r"src\auth.cpp")
m = re.search(r"int login_page\(.*?\n}\n", AUTH, re.S)
body = m.group(0) if m else ""
lock_at, select_at = body.find("login_locked_for("), body.find("db_select(")
check("login_page checks login_locked_for() before the database query (and so before any hashing)",
      0 <= lock_at < select_at, (lock_at, select_at))

inc = os.path.join(work, "include")
shutil.copytree(os.path.join(ROOT, "include"), inc)
text = open(os.path.join(inc, "common.h"), encoding="utf-8").read()
flags = []
if all("const int %s = %d;" % kv in text for kv in REAL.items()):
    for k, v in TEST.items():
        text = text.replace("const int %s = %d;" % (k, REAL[k]), "const int %s = %d;" % (k, v))
    open(os.path.join(inc, "common.h"), "w", encoding="utf-8").write(text)
else:
    flags = ["-DLOGIN_LIMIT_MISSING"]   # old code: build anyway, so the missing behaviour itself is shown below

try:
    c = subprocess.run(["g++", "-std=c++20", "-Wall", "-o", exe, os.path.join(ROOT, "tests", "login_limit_check.cpp"),
                        "-I" + inc, "-I" + os.path.join(BASE, "include"),
                        "-lws2_32", "-lbcrypt", "-static-libgcc", "-static-libstdc++"] + flags, capture_output=True, text=True)
    if c.returncode != 0:
        print(c.stderr[:3000])
        sys.exit("build failed")
    r = subprocess.run([exe], capture_output=True, text=True, encoding="utf-8", cwd=ROOT, timeout=120)   # cwd: it loads templates/
    print(r.stdout + r.stderr[-1000:])
    check("login_limit_check.exe: every check passed", r.returncode == 0 and "FAILURES: 0" in r.stdout, "exit %d" % r.returncode)
    check("it ran with the short test settings", "SETTINGS max=5 window=4 lock=2 track_max=100" in r.stdout)
finally:
    shutil.rmtree(work, ignore_errors=True)

print("FAILED: %d" % fails if fails else "ALL PASSED")
sys.exit(1 if fails else 0)
