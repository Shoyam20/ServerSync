// pool_wait_check.cpp - tests the wait limit of get_conn() in src/db.cpp against the throwaway test MySQL (127.0.0.1:3399, root,
// no password). src/db.cpp is #included so the pool arrays and open_conn() are reachable; the login settings are filled in here,
// so init_db() and db.conf are never used. tests/test_pool_wait.py builds it with DB_POOL_WAIT_MS = 500 (a patched copy of common.h).
// A get_conn() that never returns must not hang the test: main waits at most 3 s for it, then prints what it saw and exits.
#include "../src/db.cpp"
#include <atomic>
#include <cstdlib>
#include <iostream>

#ifdef POOL_WAIT_MISSING            // common.h without DB_POOL_WAIT_MS / db_pool_busy (the old code): stand-ins so it still builds
const int DB_POOL_WAIT_MS = 500;
bool db_pool_busy() { return false; }
#endif

// ---- stubs for what db.cpp expects from other files ----
static mutex out_lock;
static int busy_lines = 0;                  // how many "no free connection after ..." lines get_conn() logged
static string busy_line;                    // the last one
static thread_local string tname = "MAIN";  // so the log line shows WHICH thread gave up
void log_tag(const string& tag, const string& msg) {
    lock_guard<mutex> g(out_lock);
    if (msg.find("no free connection after") != string::npos) { busy_lines++; busy_line = "[" + tag + "] " + msg; }
    cerr << "[" << tag << "] " << msg << endl;
}
int thread_id() { return 0; }
string thread_name() { return tname; }
string trim(const string& s) { return s; }
void log_verbose(const string& tag, const string& msg) { (void)tag; (void)msg; }
void metric_checkout(bool) {}

using Clock = chrono::steady_clock;
static long long ms_since(Clock::time_point t0) { return chrono::duration_cast<chrono::milliseconds>(Clock::now() - t0).count(); }

// waits until stage >= want, at most limit_ms. false = the other thread is still stuck
static bool wait_stage(atomic<int>& stage, int want, int limit_ms) {
    auto t0 = Clock::now();
    while (stage.load() < want) {
        if (ms_since(t0) > limit_ms) return false;
        this_thread::sleep_for(chrono::milliseconds(5));
    }
    return true;
}

[[noreturn]] static void give_up(const string& what) {
    cout << what << endl;
    cout << "STUCK 1" << endl;              // the waiting get_conn() never returned
    cout.flush();
    std::_Exit(3);                          // the stuck thread cannot be joined: leave without waiting for it
}

int main() {
    db_host = "127.0.0.1"; db_user = "root"; db_pass = ""; db_name = "ecommerce_db"; db_port = 3399;
    mysql_library_init(0, nullptr, nullptr);
    for (int i = 0; i < DB_POOL; i++) {         // same as init_db(): the pool is filled with open_conn()
        pool[i] = open_conn();
        if (pool[i] == nullptr) { cerr << "cannot open the pool" << endl; return 2; }
        free_ids[free_count++] = i + 1;
    }
    free_sem.release(DB_POOL);
    cout << "WAIT_MS " << DB_POOL_WAIT_MS << endl;

    // the main thread takes EVERY connection (like busy workers + logger/cleanup/delivery threads)
    int hid[DB_POOL];
    int held = 0;
    for (int i = 0; i < DB_POOL; i++) if (get_conn(hid[i]) != nullptr) held++;
    cout << "HELD " << held << " of " << DB_POOL << endl;

    atomic<int> stage{0};
    long long t_ms = -1, w_ms = -1;
    bool t_null = false, t_busy = false, w_ok = false, w_busy = true, w_query = false;
    int t_id = -1;
    thread waiter([&] {
        tname = "WAITER";
        // 1) nothing free and nobody gives one back: must give up after DB_POOL_WAIT_MS
        auto t0 = Clock::now();
        int id = -1;
        MYSQL* m = get_conn(id);
        t_ms = ms_since(t0); t_null = (m == nullptr); t_id = id; t_busy = db_pool_busy();
        if (m != nullptr) put_conn(id);
        stage = 1;
        // 2) wait again; main gives one connection back after ~150 ms: this get_conn must wake up and succeed
        t0 = Clock::now();
        m = get_conn(id);
        w_ms = ms_since(t0); w_ok = (m != nullptr); w_busy = db_pool_busy();
        if (m != nullptr) {
            vector<vector<string>> rows;
            w_query = db_select_on(m, "SELECT 1", {}, rows) && rows.size() == 1 && rows[0][0] == "1";
            put_conn(id);
        }
        stage = 2;
    });

    if (!wait_stage(stage, 1, 3000)) give_up("TIMEOUT_RETURNED 0");
    cout << "TIMEOUT_RETURNED 1" << endl;
    cout << "TIMEOUT_MS " << t_ms << endl;
    cout << "TIMEOUT_NULL " << (t_null ? 1 : 0) << " id=" << t_id << endl;
    cout << "TIMEOUT_BUSY " << (t_busy ? 1 : 0) << endl;
    cout << "MAIN_BUSY " << (db_pool_busy() ? 1 : 0) << endl;        // the flag is per thread: main's own get_conns worked
    cout << "BUSY_LINES " << busy_lines << endl;
    cout << "BUSY_LINE " << busy_line << endl;

    this_thread::sleep_for(chrono::milliseconds(150));
    put_conn(hid[0]);                           // one connection comes back: the waiter must get it now, not after a timeout
    if (!wait_stage(stage, 2, 3000)) give_up("WAKE_RETURNED 0");
    waiter.join();
    cout << "WAKE_RETURNED 1" << endl;
    cout << "WAKE_MS " << w_ms << endl;
    cout << "WAKE_OK " << (w_ok ? 1 : 0) << " query=" << (w_query ? 1 : 0) << endl;
    cout << "WAKE_BUSY " << (w_busy ? 1 : 0) << endl;

    for (int i = 1; i < DB_POOL; i++) put_conn(hid[i]);
    cout << "FREE " << db_free_connections() << " of " << DB_POOL << endl;
    vector<vector<string>> rows;                // the pool still works afterwards
    cout << "AFTER_QUERY " << ((db_select("SELECT 1", {}, rows) && rows.size() == 1) ? 1 : 0) << endl;
    cout << "STUCK 0" << endl;
    return 0;
}
