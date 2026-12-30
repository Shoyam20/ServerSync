# test_pool_wait.py - the wait limit of get_conn() (src/db.cpp), on a throwaway MySQL (see throwaway_mysql.py; never your real database,
# never db.conf). Workers and the logger/cleanup/delivery threads share DB_POOL connections. If all are busy and MySQL is slow,
# get_conn() must give up after DB_POOL_WAIT_MS (the request then gets 503 "busy") instead of blocking every worker forever.
# Built against a copy of include/ with DB_POOL_WAIT_MS = 500 (the real common.h is untouched).
#     python tests\test_pool_wait.py
import os, re, shutil, subprocess, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import throwaway_mysql as t

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MYSQL_DIR = os.environ.get("MYSQL_DIR", r"C:\Program Files\MySQL\MySQL Server 8.0")
work = tempfile.mkdtemp(prefix="serversync_poolwait_")
exe = os.path.join(work, "pool_wait_check.exe")
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  | " + str(detail)[:400]))
    if not ok:
        fails += 1


def read(rel):
    return open(os.path.join(ROOT, rel), encoding="utf-8").read()


COMMON = read(r"include\common.h")
DB = read(r"src\db.cpp")
check("common.h: DB_POOL_WAIT_MS = 5000 next to DB_POOL, and bool db_pool_busy() is declared",
      "const int DB_POOL_WAIT_MS = 5000;" in COMMON and "bool db_pool_busy();" in COMMON)
check("db.cpp get_conn() waits with try_acquire_for(DB_POOL_WAIT_MS), never with an endless acquire()",
      "free_sem.acquire()" not in DB and "free_sem.try_acquire_for(chrono::milliseconds(DB_POOL_WAIT_MS))" in DB, "")

# copy of include/ with a short wait so the test is quick
inc = os.path.join(work, "include")
shutil.copytree(os.path.join(ROOT, "include"), inc)
text = open(os.path.join(inc, "common.h"), encoding="utf-8").read()
flags = []
if "const int DB_POOL_WAIT_MS = 5000;" in text:
    text = text.replace("const int DB_POOL_WAIT_MS = 5000;", "const int DB_POOL_WAIT_MS = 500;")
    open(os.path.join(inc, "common.h"), "w", encoding="utf-8").write(text)
else:
    flags = ["-DPOOL_WAIT_MISSING"]     # old code: build anyway, so the endless wait itself is shown below

r = subprocess.run(["g++", "-std=c++20", "-o", exe, os.path.join(ROOT, "tests", "pool_wait_check.cpp"), "-I" + inc,
                    "-I" + MYSQL_DIR + "\\include", "-L" + MYSQL_DIR + "\\lib", "-lmysql", "-lws2_32", "-lbcrypt"] + flags,
                   capture_output=True, text=True)
if r.returncode != 0:
    print(r.stderr[:3000])
    shutil.rmtree(work, ignore_errors=True)
    sys.exit(1)
env = dict(os.environ)
env["PATH"] = MYSQL_DIR + "\\lib;" + env["PATH"]

t.start()
try:
    t.run("CREATE DATABASE ecommerce_db")
    p = subprocess.run([exe], capture_output=True, text=True, env=env, timeout=60)
    res = {}
    for line in p.stdout.splitlines():
        k, _, v = line.partition(" ")
        res[k] = v
    out = p.stdout + p.stderr[-500:]

    check("the check holds all DB_POOL connections and runs with DB_POOL_WAIT_MS = 500",
          res.get("WAIT_MS") == "500" and res.get("HELD", "").startswith("4 of 4"), out)
    check("pool exhausted: the waiting get_conn() RETURNS (it did not block for 3 s or more)",
          res.get("TIMEOUT_RETURNED") == "1" and res.get("STUCK") == "0", out)
    ms = int(res.get("TIMEOUT_MS", "-1"))
    check("...after about DB_POOL_WAIT_MS (400 to 2000 ms), with nullptr and id = 0",
          400 <= ms <= 2000 and res.get("TIMEOUT_NULL") == "1 id=0", out)
    check("...db_pool_busy() is true on that thread, and false on the thread whose get_conn() worked",
          res.get("TIMEOUT_BUSY") == "1" and res.get("MAIN_BUSY") == "0", out)
    check("...and one log line '[DB] no free connection after 500 ms (WAITER)'",
          res.get("BUSY_LINES") == "1" and res.get("BUSY_LINE") == "[DB] no free connection after 500 ms (WAITER)", out)
    wake = int(res.get("WAKE_MS", "-1"))
    check("a waiting get_conn() wakes up as soon as another thread calls put_conn (~150 ms, well before the 500 ms limit)",
          res.get("WAKE_RETURNED") == "1" and 100 <= wake < 450, out)
    check("...it gets a working connection and db_pool_busy() is false again on that same thread",
          res.get("WAKE_OK") == "1 query=1" and res.get("WAKE_BUSY") == "0", out)
    check("afterwards every connection is back (db_free_connections() == DB_POOL) and the pool still works",
          res.get("FREE") == "4 of 4" and res.get("AFTER_QUERY") == "1", out)
finally:
    t.stop()
    shutil.rmtree(work, ignore_errors=True)

print("FAILED: %d" % fails if fails else "ALL PASSED")
sys.exit(1 if fails else 0)
