// login_limit_check.cpp - tests the login rate limiter in src/auth.cpp through the real login_page(), with a fake database and the
// real password hashing (PBKDF2). No MySQL, no sockets, no db.conf. tests/test_login_limit.py builds it against a copy of include/
// with LOGIN_LOCK_SECONDS = 2, LOGIN_FAIL_WINDOW_SECONDS = 4 and LOGIN_TRACK_MAX = 100, and runs it from the project folder
// (it loads templates/). The page files are #included so the limiter's map (login_track) can be looked at directly.
#include "../src/pages.cpp"
#include "../src/auth.cpp"
#include "../src/shop.cpp"
#include "../src/cart.cpp"
#include "../src/checkout.cpp"
#include "../src/admin.cpp"
#include <atomic>
#include <iostream>
#include <thread>

#ifdef LOGIN_LIMIT_MISSING          // the old code has no limiter: stand-ins so this still builds and the checks show what is missing
const int LOGIN_MAX_FAILS = 5;
const int LOGIN_FAIL_WINDOW_SECONDS = 4;
const int LOGIN_LOCK_SECONDS = 2;
const int LOGIN_TRACK_MAX = 100;
struct LoginTrack { int fails = 0; };
static map<string, LoginTrack> login_track;
static mutex login_track_lock;
static int login_locked_for(const string&) { return 0; }
static void login_failed(const string&) {}
#endif

// ---- capture what the page code sends and logs ----
static int sent_status = 0;
static string sent_type, sent_body, sent_extra;
void send_response(SOCKET, int status, const string& type, const string& body, const string& extra) {
    sent_status = status; sent_type = type; sent_body = body; sent_extra = extra;
}
static mutex log_mx;
static vector<string> logs;
void log_tag(const string& tag, const string& msg) { lock_guard<mutex> g(log_mx); logs.push_back("[" + tag + "] " + msg); }
int thread_id() { return 0; }

// ---- fake database: two real accounts; every SELECT is counted (a locked attempt must not reach the DB or the hash) ----
static string known_hash;
static int select_calls = 0;
bool db_select(const string& sql, const vector<string>& args, vector<vector<string>>& rows, int*) {
    select_calls++;
    rows.clear();
    if (sql.find("FROM users WHERE email") != string::npos && !args.empty()) {
        string e = lower_ascii(args[0]);                    // MySQL's email column compares case-insensitively too
        if (e == "known@x.com") rows = {{"1", known_hash}};
        if (e == "second@x.com") rows = {{"2", known_hash}};
    }
    return true;
}
int db_exec(const string&, const vector<string>&, int*) { return 1; }      // the session INSERT works
bool db_scalar(const string&, string&, int*) { return false; }

// ---- everything else the page files need to link (never reached here) ----
OrderResult order_change(int, const string&, int, bool, const string&) { return OrderResult(); }
bool order_transition_ok(const string&, const string&) { return false; }
RoleResult role_change(int, int, const string&) { return RoleResult(); }
void admin_audit(int, const string&, const string&) {}
long long now_us() { return 1000000; }
MYSQL* get_conn(int& id) { id = 0; return nullptr; }
void put_conn(int) {}
bool db_pool_busy() { return false; }
void db_pool_busy_reset() {}
bool db_select_on(MYSQL*, const string&, const vector<string>&, vector<vector<string>>& rows, int*) { rows.clear(); return true; }
CheckoutResult do_checkout(int, int, const PaymentInfo&) { return CheckoutResult(); }
PasswordResult password_change(int, const string&, const string&, const string&) { return PasswordResult(); }
const StaticFile* find_static(const string&) { return nullptr; }
string address_check(Address&) { return ""; }
AddressResult address_save(int, const Address&, bool) { return AddressResult(); }
AddressResult address_delete(int, int) { return AddressResult(); }
AddressResult address_set_default(int, int) { return AddressResult(); }
string order_next_status(const string&) { return ""; }
int order_eta_seconds(const string&) { return 0; }
int db_exec_on(MYSQL*, const string&, const vector<string>&, int*) { return -1; }
int find_active_cart(MYSQL*, int) { return 0; }
int get_active_cart(MYSQL*, int) { return 1; }
bool cart_add(MYSQL*, int, const string&, const string&) { return true; }
Metrics metrics_snapshot() { return Metrics(); }
int cart_set_qty(MYSQL*, int, const string&, const string&) { return -1; }
int cart_remove(MYSQL*, int, const string&) { return -1; }
bool cart_items(MYSQL*, int, vector<vector<string>>&) { return false; }
int cart_count(MYSQL*, int) { return 0; }
string trim(const string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// ---- helpers ----
static int fails = 0;
static void check(const string& name, bool ok, const string& got = "") {
    cout << (ok ? "PASS " : "FAIL ") << name << (ok || got.empty() ? "" : " | got " + got) << endl;
    if (!ok) fails++;
}
static bool has(const string& hay, const string& needle) { return hay.find(needle) != string::npos; }
static const string RIGHT = "Right#Pass123", WRONG = "wrong-password";
static const string LOCK_MSG = "Too many failed attempts. Please wait " + to_string(LOGIN_LOCK_SECONDS) + " seconds and try again.";
static const string RETRY = "Retry-After: " + to_string(LOGIN_LOCK_SECONDS) + "\r\n";

static int login(const string& email, const string& pw) {
    Request r;
    r.method = "POST"; r.path = "/login"; r.target = "/login"; r.client_ip = "127.0.0.1";
    r.form = {{"email", email}, {"password", pw}};
    sent_status = 0; sent_body = ""; sent_type = ""; sent_extra = "";
    return login_page(0, r);
}
static bool logged_in() { return sent_status == 302 && has(sent_extra, "Set-Cookie: session_id="); }
static string statuses(const string& email, const string& pw, int n) {     // "401,401,..." for n attempts
    string s;
    for (int i = 0; i < n; i++) s += (i ? "," : "") + to_string(login(email, pw));
    return s;
}
static size_t tracked() { lock_guard<mutex> g(login_track_lock); return login_track.size(); }
static int fails_of(const string& key) {
    lock_guard<mutex> g(login_track_lock);
    auto it = login_track.find(key);
    return it == login_track.end() ? -1 : it->second.fails;
}
static double avg_ms(const string& email, const string& pw, int n) {
    auto t0 = chrono::steady_clock::now();
    for (int i = 0; i < n; i++) login(email, pw);
    return chrono::duration<double, milli>(chrono::steady_clock::now() - t0).count() / n;
}

int main() {
    if (!load_templates("templates")) { cout << "TEMPLATES MISSING" << endl; return 2; }
    known_hash = hash_password(RIGHT);
    cout << "SETTINGS max=" << LOGIN_MAX_FAILS << " window=" << LOGIN_FAIL_WINDOW_SECONDS << " lock=" << LOGIN_LOCK_SECONDS
         << " track_max=" << LOGIN_TRACK_MAX << endl;

    // 1) 4 wrong, then the right password: logged in, and the counter is gone
    string s = statuses("known@x.com", WRONG, 4);
    check("4 wrong passwords: all plain 401", s == "401,401,401,401", s);
    check("...the 4 failures are counted", fails_of("known@x.com") == 4, to_string(fails_of("known@x.com")));
    login("known@x.com", RIGHT);
    check("...then the right password logs in (302 + session cookie)", logged_in(), to_string(sent_status));
    check("...and the success clears the counter (no entry left)", fails_of("known@x.com") == -1, to_string(fails_of("known@x.com")));
    s = statuses("known@x.com", WRONG, 4);
    login("known@x.com", RIGHT);
    check("...so 4 more wrong + right still logs in (the old 4 do not count)", s == "401,401,401,401" && logged_in(), s);

    // 2) 5 wrong (mixed case + spaces: the same account), then the RIGHT password: 429, not logged in
    s = statuses("  Known@X.com ", WRONG, 5);
    auto locked_at = chrono::steady_clock::now();
    check("5 wrong passwords (email in other case/spaces): all 401 - the 5th still shows the normal message", s == "401,401,401,401,401", s);
    string body401 = sent_body;
    int sel = select_calls;
    size_t log_n = logs.size();
    int st = login("known@x.com", RIGHT);
    check("...then the RIGHT password is refused with 429", st == 429 && sent_status == 429, to_string(st));
    check("...not logged in (no session cookie)", !has(sent_extra, "Set-Cookie: session_id="), sent_extra);
    check("...with '" + RETRY.substr(0, RETRY.size() - 2) + "'", has(sent_extra, RETRY), sent_extra);
    check("...the login page with the email kept and the lock message", has(sent_body, "known@x.com") && has(sent_body, LOCK_MSG) &&
          has(sent_body, "name=\"password\""), sent_body.substr(0, 200));
    check("...no database query was made", select_calls == sel, to_string(select_calls - sel));
    string body429_known = sent_body, extra429_known = sent_extra;
    bool line = false, leak = false;
    for (size_t i = log_n; i < logs.size(); i++) {
        if (logs[i] == "[PAGE] login locked") line = true;
        if (has(lower_ascii(logs[i]), "known@x.com")) leak = true;
    }
    check("...one log line '[PAGE] login locked', without the email", line && !leak && logs.size() == log_n + 1,
          logs.size() > log_n ? logs.back() : "(nothing logged)");

    // 3) another account is not affected
    login("second@x.com", RIGHT);
    check("another account logs in normally while known@x.com is locked", logged_in(), to_string(sent_status));
    check("another email with a wrong password gets the normal 401", login("other@x.com", WRONG) == 401 && !has(sent_body, LOCK_MSG));

    // 4) a locked attempt does not run the password hash
    sel = select_calls;
    double locked_ms = avg_ms("known@x.com", RIGHT, 20);
    bool all_429 = sent_status == 429 && select_calls == sel;
    double hashed_ms = avg_ms("timing@x.com", WRONG, 4);       // 4: stays below the lock
    cout << "TIMING locked=" << locked_ms << " ms, normal failure=" << hashed_ms << " ms" << endl;
    check("a locked attempt makes no DB query (so it never reaches verify_password)", all_429, to_string(select_calls - sel));
    check("a locked attempt is much faster than a hashed one (< 1/4 of the time)", locked_ms * 4 < hashed_ms,
          to_string(locked_ms) + " vs " + to_string(hashed_ms));

    // 5) unknown email: limited exactly like a known one, and the answer does not reveal which one exists
    s = statuses("ghost@x.com", WRONG, 5);
    string body401_ghost = sent_body;
    st = login("ghost@x.com", RIGHT);
    auto same = [](string a, const string& from) { size_t p; while ((p = a.find(from)) != string::npos) a.replace(p, from.size(), "EMAIL"); return a; };
    check("unknown email: 5 failures give the same 401s, then 429", s == "401,401,401,401,401" && st == 429, s + " then " + to_string(st));
    check("...same 401 page as for a real account (only the email differs)", same(body401_ghost, "ghost@x.com") == same(body401, "Known@X.com"));
    check("...same 429: Retry-After and the whole page (only the email differs)",
          sent_extra == extra429_known && same(sent_body, "ghost@x.com") == same(body429_known, "known@x.com"));

    // 6) after the lock time: login works again, and the count starts from zero
    this_thread::sleep_until(locked_at + chrono::milliseconds(LOGIN_LOCK_SECONDS * 1000 + 300));
    check("after LOGIN_LOCK_SECONDS the lock is over", login_locked_for("known@x.com") == 0);
    st = login("known@x.com", WRONG);
    check("...one wrong password then is a normal 401 (does not lock again at once)", st == 401, to_string(st));
    login("known@x.com", RIGHT);
    check("...and the right password logs in", logged_in(), to_string(sent_status));

    // 7) failures older than the window are forgotten
    s = statuses("win@x.com", WRONG, 4);
    this_thread::sleep_for(chrono::milliseconds(LOGIN_FAIL_WINDOW_SECONDS * 1000 + 300));
    s += "|" + statuses("win@x.com", WRONG, 4);
    check("4 failures, wait longer than the window, 4 more: never locked (only failures within the window count)",
          s == "401,401,401,401|401,401,401,401" && login_locked_for("win@x.com") == 0, s);

    // 8) thread safety: 8 threads x 100 failures on one email at once, with readers
    atomic<bool> go{false}, stop{false};
    vector<thread> ts;
    for (int t = 0; t < 8; t++)
        ts.emplace_back([&] { while (!go) this_thread::yield(); for (int i = 0; i < 100; i++) login_failed("race@x.com"); });
    thread reader([&] { while (!go) this_thread::yield(); while (!stop) login_locked_for("race@x.com"); });
    go = true;
    for (auto& t : ts) t.join();
    stop = true;
    reader.join();
    int left = login_locked_for("race@x.com");
    check("8 threads x 100 failures at once: no crash, exactly LOGIN_MAX_FAILS counted (locked, then no more counting)",
          fails_of("race@x.com") == LOGIN_MAX_FAILS, to_string(fails_of("race@x.com")));
    check("...and the email is locked for 1..LOGIN_LOCK_SECONDS seconds", left >= 1 && left <= LOGIN_LOCK_SECONDS, to_string(left));

    // 9) memory bound: never more than LOGIN_TRACK_MAX emails; very long "emails" are cut
    login_failed(string(100000, 'a') + "@x.com");
    size_t longest = 0;
    {
        lock_guard<mutex> g(login_track_lock);
        for (auto& e : login_track) longest = max(longest, e.first.size());
    }
    check("a 100 KB 'email' is kept as at most 254 characters", longest <= 254 && longest > 0, to_string(longest));
    size_t biggest = 0;
    for (int i = 0; i < LOGIN_TRACK_MAX + 50; i++) {
        login_failed("bulk" + to_string(i) + "@x.com");
        biggest = max(biggest, tracked());
    }
    check("tracking LOGIN_TRACK_MAX + 50 emails: the map never grows past LOGIN_TRACK_MAX", biggest == (size_t)LOGIN_TRACK_MAX,
          to_string(biggest));
    for (int i = 0; i < LOGIN_MAX_FAILS; i++) login_failed("late@x.com");
    check("...when full (nothing expired) a new email is not tracked, and nothing crashes", fails_of("late@x.com") == -1 &&
          tracked() == (size_t)LOGIN_TRACK_MAX, to_string(fails_of("late@x.com")));
    this_thread::sleep_for(chrono::milliseconds(LOGIN_FAIL_WINDOW_SECONDS * 1000 + 300));
    login_failed("late@x.com");
    check("...once old entries expire they are removed and new emails are tracked again", fails_of("late@x.com") == 1 &&
          tracked() <= (size_t)LOGIN_TRACK_MAX, to_string(tracked()));

    cout << "FAILURES: " << fails << endl;
    return fails ? 1 : 0;
}
