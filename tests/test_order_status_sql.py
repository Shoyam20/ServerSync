# test_order_status_sql.py - (1) audit: every status / reason / payment method value used in src\*.cpp is allowed by
# the CHECK constraints in sql\ecommerce_db.sql, (2) sql\migrations\alter_008_order_tracking.sql on an OLD database
# with data (the one that brings an older status list up to the five-step flow).
# Uses a throwaway MySQL (throwaway_mysql.py). Never reads or writes db.conf, never touches your real database.
#     python tests\test_order_status_sql.py
import glob, os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import throwaway_mysql as db

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
fails = 0

def check(name, cond, extra=""):
    global fails
    print(("PASS " if cond else "FAIL ") + name + ((" | " + extra) if extra else ""))
    if not cond:
        fails += 1

def read(p):
    with open(os.path.join(ROOT, p), encoding="utf-8") as f:
        return f.read()

schema = read(r"sql\ecommerce_db.sql")
FINAL = ["PLACED", "PACKED", "SHIPPED", "OUT_FOR_DELIVERY", "DELIVERED", "CANCELLED"]   # five-step flow + CANCELLED
OLD = ["PLACED", "SHIPPED", "DELIVERED", "CANCELLED"]          # what an older database has
METHODS = ["COD", "UPI", "CARD", "NETBANKING"]

# ---------- 1. audit: values used by the code vs CHECK constraints ----------
def allowed(constraint):
    m = re.search(r"CONSTRAINT %s CHECK \(\w+ IN \(([^)]*)\)\)" % constraint, schema)
    return re.findall(r"'(\w+)'", m.group(1)) if m else []

allow = {"orders.status": allowed("chk_orders_status"), "payments.status": allowed("chk_payments_status"),
         "payments.method": allowed("chk_payments_method"),
         "cart.status": allowed("chk_cart_status"), "user_sessions.end_reason": allowed("chk_sessions_end_reason")}
check("orders.status CHECK is " + "/".join(FINAL), allow["orders.status"] == FINAL, str(allow["orders.status"]))
check("orders.status DEFAULT is PLACED (what the code inserts)", re.search(r"status\s+VARCHAR\(20\) NOT NULL DEFAULT 'PLACED',\s+created_at", schema))

used = []     # (column, value, file)
for path in glob.glob(os.path.join(ROOT, "src", "*.cpp")):
    text = open(path, encoding="utf-8").read()
    name = os.path.basename(path)
    for m in re.finditer(r'"([^"]*\b(?:status|end_reason)\s*=\s*\'(\w+)\'[^"]*)"', text):
        stmt, value = m.group(1), m.group(2)
        col = "user_sessions.end_reason" if "end_reason" in stmt else (
              "cart.status" if re.search(r"\bcart\b", stmt) and "user_sessions" not in stmt and "orders" not in stmt else None)
        if col:
            used.append((col, value, name))
    # checkout: INSERT INTO orders (..., status, next_step_at) SELECT ..., 'PLACED', <next step>
    for m in re.finditer(r"INSERT INTO orders \(user_id, cart_id, total, status(?:, next_step_at)?\) \"\s*\"SELECT [^\"]*'(\w+)'", text):
        used.append(("orders.status", m.group(1), name))
    # status changes: every status in the FLOW list, plus CANCELLED (order_change)
    for m in re.finditer(r"\bFLOW\[\]\s*=\s*\{([^}]*)\}", text):
        used += [("orders.status", v, name) for v in re.findall(r'"(\w+)"', m.group(1))]
    if re.search(r'\bto == "CANCELLED"', text):
        used.append(("orders.status", "CANCELLED", name))
    # payments INSERT: method and status are bound (?); the status values are the literals in its bind list
    for m in re.finditer(r"INSERT INTO payments \(order_id, amount, method, pay_detail, txn_ref, status, paid_at\) \"[^{]*\{([^}]*)\}", text):
        used += [("payments.status", v, name) for v in re.findall(r'"(\w+)"', m.group(1))]
    # payments UPDATEs (delivered -> PAID, cancelled -> REFUNDED / CANCELLED)
    for m in re.finditer(r'"(UPDATE payments SET status = [^"]*)"', text):
        used += [("payments.status", v, name) for v in re.findall(r"'(\w+)'", m.group(1))]
    # payment methods the checkout form accepts (pay.method == "X"); anything else is refused before the INSERT
    for v in re.findall(r'\bpay\.method == "(\w+)"', text):
        used.append(("payments.method", v, name))

check("the audit found the values the code uses (orders, payments, cart, sessions)",
      {c for c, v, f in used} >= {"orders.status", "payments.status", "payments.method", "cart.status",
                                  "user_sessions.end_reason"}, str(sorted({c for c, v, f in used})))
for col, value, f in sorted(set(used)):
    check("%s = '%s' (used in %s) is allowed by the schema" % (col, value, f), value in allow[col], "allowed: %s" % allow[col])
check("checkout inserts orders.status 'PLACED'", ("orders.status", "PLACED", "db.cpp") in used, str(sorted(set(used))))
check("the status flow in db.cpp uses all six schema values", {v for c, v, f in used if c == "orders.status"} == set(FINAL),
      str(sorted({v for c, v, f in used if c == "orders.status"})))
check("an older database's list (PLACED/SHIPPED/DELIVERED/CANCELLED) already allows what the code inserts",
      "PLACED" in OLD)
check("payments.method CHECK is " + "/".join(METHODS) + " and checkout accepts exactly those",
      allow["payments.method"] == METHODS and {v for c, v, f in used if c == "payments.method"} == set(METHODS),
      "%s vs %s" % (allow["payments.method"], sorted({v for c, v, f in used if c == "payments.method"})))
check("payments.method DEFAULT is 'COD'", re.search(r"method\s+VARCHAR\(30\) NOT NULL DEFAULT 'COD'", schema))

# ---------- 2. alter_008 on an old database that has data ----------
# An older database: the four-value status list, no orders.next_step_at, no order_status_history (all added by alter_008).
old_schema = re.sub(r"\n\s*-- When the server's delivery thread[^\n]*\n\s*next_step_at DATETIME NULL,", "", schema, count=1)
old_schema = re.sub(r"CONSTRAINT chk_orders_status CHECK \(status IN \('PLACED', 'PACKED', 'SHIPPED', 'OUT_FOR_DELIVERY', 'DELIVERED', 'CANCELLED'\)\),\s*INDEX idx_orders_next_step \(next_step_at\)",
                    "CONSTRAINT chk_orders_status CHECK (status IN ('PLACED', 'SHIPPED', 'DELIVERED', 'CANCELLED'))", old_schema, count=1)
old_schema = re.sub(r"CREATE TABLE order_status_history \(.*?\) ENGINE=InnoDB;", "", old_schema, count=1, flags=re.S)
assert "('PLACED', 'SHIPPED', 'DELIVERED', 'CANCELLED')" in old_schema
assert "next_step_at" not in old_schema and "CREATE TABLE order_status_history" not in old_schema

def sql(q, **kw):
    return db.run(q, "ecommerce_db", **kw)

def order(status, n):
    sql("INSERT INTO cart (user_id, status) VALUES (1,'CHECKED_OUT')")
    cid = sql("SELECT MAX(cart_id) FROM cart")
    return sql("INSERT INTO orders (user_id, cart_id, total, status) VALUES (1, %s, %d.00, '%s')" % (cid, n * 100, status),
               expect_error=True)

try:
    db.start()

    db.run(old_schema)
    sql("INSERT INTO users (name,email,password) VALUES ('a','a@x.com','secret1')")
    for i, st in enumerate(["PLACED", "PLACED", "SHIPPED", "DELIVERED", "CANCELLED"], start=1):
        failed, err = order(st, i)
        assert not failed, err
    failed, err = order("PLACED", 6)
    check("OLD database accepts what the code inserts: status 'PLACED'", not failed, err[:80])
    failed, err = order("PACKED", 7)
    check("OLD database rejects 'PACKED' (the delivery thread's first step would fail)",
          failed and "chk_orders_status" in err, err[:80])

    db.run(read(r"sql\migrations\alter_008_order_tracking.sql"))
    rows = sql("SELECT status, COUNT(*) FROM orders GROUP BY status ORDER BY status").replace("\n", "|")
    check("ALTER keeps all data and renames nothing (PLACED stays PLACED)",
          rows == "CANCELLED\t1|DELIVERED\t1|PLACED\t3|SHIPPED\t1", rows)
    hist = sql("SELECT COUNT(*), SUM(status = 'PLACED'), "
               "(SELECT COUNT(*) FROM orders WHERE next_step_at IS NOT NULL) FROM order_status_history")
    check("ALTER adds one PLACED history row per existing order and leaves next_step_at NULL",
          hist == "6\t6\t0", hist)
    for st in FINAL:
        failed, err = order(st, 9)
        check("after the ALTER: '%s' is accepted" % st, not failed, err[:80])
    for bad in ["FOO", "SHIPED", "CONFIRMED"]:   # CONFIRMED was allowed by alter_002 and removed by alter_008
        failed, err = order(bad, 9)
        check("after the ALTER: '%s' is rejected" % bad, failed and "3819" in err, err[:80])

    # fresh database from ecommerce_db.sql: same behaviour, no migration
    db.run(schema)
    sql("INSERT INTO users (name,email,password) VALUES ('a','a@x.com','secret1')")
    for st in FINAL:
        failed, err = order(st, 1)
        check("fresh ecommerce_db.sql accepts '%s'" % st, not failed, err[:80])
    sql("INSERT INTO cart (user_id, status) VALUES (1,'CHECKED_OUT')")
    cid = sql("SELECT MAX(cart_id) FROM cart")
    sql("INSERT INTO orders (user_id,cart_id,total) VALUES (1, %s, 1.00)" % cid)
    check("fresh schema: default status is PLACED", sql("SELECT status FROM orders WHERE cart_id=%s" % cid) == "PLACED")
finally:
    db.stop()

print("FAILURES:", fails)
sys.exit(1 if fails else 0)
