/* cpptest.cpp - C++ standard library runtime test (cl /MT /EHsc):
   iostream, STL containers, std::thread/mutex/condition_variable/call_once,
   thread_local (static PE TLS + dynamic init/dtor), chrono, fstream, random.
   Works identically on Windows and PetraOS.

       cpptest [temp_file_path]     default: cpptest.tmp
*/
#include <iostream>
#include <sstream>
#include <fstream>
#include <vector>
#include <string>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <numeric>
#include <memory>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <random>
#include <cstdio>
#include <cstdlib>

static void die(const std::string &msg)
{
    std::cout << "cpptest: FAIL " << msg << std::endl;
    std::exit(1);
}

/* Static TLS with non-zero initializer (lives in .tls template) */
thread_local int g_tls_pod = 12345;
thread_local int g_tls_zero = 0;

/* Dynamic thread_local with constructor + destructor */
static std::atomic<int> g_tls_ctors{0};
static std::atomic<int> g_tls_dtors{0};

struct TlsObj {
    int magic;
    int value;
    TlsObj() : magic(0x5A5A), value(77) { g_tls_ctors.fetch_add(1); }
    ~TlsObj()
    {
        if (magic == 0x5A5A) {
            g_tls_dtors.fetch_add(1);
        }

        magic = 0;
    }
};

thread_local TlsObj g_tls_obj;

static void test_containers_and_streams()
{
    std::vector<int> v(1000);
    std::iota(v.begin(), v.end(), 1);
    std::reverse(v.begin(), v.end());
    std::sort(v.begin(), v.end());

    long long sum = std::accumulate(v.begin(), v.end(), 0LL);
    if (sum != 500500LL) {
        die("vector sum");
    }

    std::map<std::string, int> m;
    std::unordered_map<std::string, int> um;
    for (int i = 0; i < 64; i++) {
        std::string k = "key_" + std::to_string(i);
        m[k] = i * 3;
        um[k] = i * 5;
    }

    if (m["key_42"] != 126 || um["key_42"] != 210) {
        die("map/unordered_map");
    }

    std::ostringstream oss;
    oss << "val=" << 42 << " str=" << std::string("cpp") << " hex=" << std::hex << 0xCAFE;

    if (oss.str() != "val=42 str=cpp hex=cafe") {
        die("ostringstream: " + oss.str());
    }

    auto sp = std::make_shared<std::vector<int>>(10, 7);

    auto sp2 = sp;
    if (sp.use_count() != 2 || (*sp2)[9] != 7) {
        die("shared_ptr");
    }

    std::cout << "cpptest: containers/streams ok" << std::endl;
}

static void test_threads_sync_and_tls()
{
    if (g_tls_pod != 12345 || g_tls_zero != 0) {
        die("main thread static TLS init");
    }

    g_tls_pod = 999;
    g_tls_zero = 888;

    if (g_tls_obj.value != 77) {
        die("main thread dynamic TLS init");
    }

    g_tls_obj.value = 111;

    constexpr int N = 6;
    std::mutex mtx;
    std::condition_variable cv;
    int arrived = 0;
    bool go = false;
    std::once_flag once;
    std::atomic<int> once_count{0};
    std::atomic<int> bad{0};
    std::vector<std::thread> threads;

    for (int id = 0; id < N; id++) {
        threads.emplace_back([&, id]() {
            /* Each thread must see fresh static & dynamic TLS values */
            if (g_tls_pod != 12345 || g_tls_zero != 0) {
                bad.fetch_add(1);
            }

            if (g_tls_obj.magic != 0x5A5A || g_tls_obj.value != 77) {
                bad.fetch_add(1);
            }

            g_tls_pod = 1000 + id;
            g_tls_zero = 2000 + id;
            g_tls_obj.value = 3000 + id;

            std::call_once(once, [&]() { once_count.fetch_add(1); });

            /* Barrier using mutex + condition_variable */
            {
                std::unique_lock<std::mutex> lk(mtx);
                arrived++;

                if (arrived == N) {
                    go = true;
                    cv.notify_all();
                } else {
                    cv.wait(lk, [&]() { return go; });
                }
            }

            /* Verify TLS remained isolated per thread across barrier */
            if (g_tls_pod != 1000 + id || g_tls_zero != 2000 + id || g_tls_obj.value != 3000 + id) {
                bad.fetch_add(1);
            }
        });
    }

    for (auto &t : threads) {
        t.join();
    }

    if (bad.load() != 0) {
        die("thread_local isolation failed");
    }

    if (once_count.load() != 1) {
        die("std::call_once count != 1");
    }

    if (g_tls_pod != 999 || g_tls_zero != 888 || g_tls_obj.value != 111) {
        die("main thread TLS clobbered");
    }

    if (g_tls_ctors.load() != N + 1) {
        die("dynamic TLS ctor count");
    }

    if (g_tls_dtors.load() != N) {
        die("dynamic TLS dtor count (FLS callbacks?)");
    }

    unsigned hc = std::thread::hardware_concurrency();
    std::cout << "cpptest: threads/sync/thread_local ok (hw=" << hc
              << ", ctors=" << g_tls_ctors.load() << ", dtors=" << g_tls_dtors.load() << ")"
              << std::endl;
}

static void test_chrono_random_fstream(const std::string &path)
{
    auto t0 = std::chrono::steady_clock::now();
    std::mt19937 rng(2026);
    std::uniform_int_distribution<int> dist(1, 1000);
    long long acc = 0;
    for (int i = 0; i < 10000; i++) {
        acc += dist(rng);
    }
    auto t1 = std::chrono::steady_clock::now();

    auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    if (us < 0 || acc <= 0) {
        die("chrono/random");
    }

    auto sys = std::chrono::system_clock::now();

    auto sec = std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
    if (sec < 1577836800LL) {
        die("system_clock before 2020");
    }

    {
        std::ofstream ofs(path, std::ios::binary);

        if (!ofs) {
            die("ofstream open");
        }

        ofs << "alpha " << acc << "\nbeta 98765\n";
    }
    {
        std::ifstream ifs(path, std::ios::binary);

        if (!ifs) {
            die("ifstream open");
        }

        std::string a, b;
        long long v1 = 0, v2 = 0;
        ifs >> a >> v1 >> b >> v2;

        if (a != "alpha" || v1 != acc || b != "beta" || v2 != 98765) {
            die("fstream roundtrip");
        }
    }
    std::remove(path.c_str());
    std::cout << "cpptest: chrono/random/fstream ok (" << us << " us)" << std::endl;
}

int main(int argc, char **argv)
{
    std::string path = argc > 1 ? argv[1] : "cpptest.tmp";
    test_containers_and_streams();
    test_threads_sync_and_tls();
    test_chrono_random_fstream(path);
    std::cout << "cpptest: PASS" << std::endl;
    return 0;
}
