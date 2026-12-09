
#include <gmpxx.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
using socket_t = SOCKET;
static constexpr socket_t INVALID_SOCK = INVALID_SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t INVALID_SOCK = -1;
static void close_socket(socket_t s) { close(s); }
#endif

static const char* DB_FILE = "prime_database.py";
static const char* CHECKPOINT_FILE = "prime_checkpoint.dat";
static const int SERVER_PORT = 8765;

std::atomic<bool> running{false};
std::atomic<bool> shutting_down{false};

std::mutex db_mutex;
std::mutex state_mutex;
std::mutex checkpoint_mutex;
std::condition_variable state_cv;

std::map<size_t, std::set<std::string>> primes_by_digits;
mpz_class next_candidate = 2;
std::string last_error;

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool atomic_write(
    const std::string& path,
    const std::string& content
) {
    const std::string tmp = path + ".tmp";

    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;

        out.write(
            content.data(),
            static_cast<std::streamsize>(content.size())
        );

        out.flush();

        if (!out.good()) return false;
    }

#ifdef _WIN32
    if (!MoveFileExA(
        tmp.c_str(),
        path.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
    )) {
        DeleteFileA(tmp.c_str());
        return false;
    }
#else
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
#endif

    return true;
}

static std::string largest_saved_locked() {
    if (primes_by_digits.empty()) return "";

    const auto& group = primes_by_digits.rbegin()->second;

    if (group.empty()) return "";

    return *group.rbegin();
}

// NEW FORMAT: one prime per line.
static void save_database() {
    std::ostringstream out;

    out << "# Automatically generated prime database\n";
    out << "# Do not edit while the C++ program is running.\n\n";
    out << "primes_by_length = {\n";

    {
        std::lock_guard<std::mutex> lock(db_mutex);

        for (const auto& [digits, values] : primes_by_digits) {
            if (values.empty()) continue;

            out << "    " << digits << ": [\n";

            for (const auto& p : values) {
                out << "        \"" << p << "\",\n";
            }

            out << "    ],\n";
        }
    }

    out << "}\n";

    if (!atomic_write(DB_FILE, out.str())) {
        std::lock_guard<std::mutex> lock(state_mutex);
        last_error = "Could not safely write prime_database.py";
    }
}

static void save_checkpoint() {
    std::lock_guard<std::mutex> checkpoint_lock(checkpoint_mutex);

    std::string value;

    {
        std::lock_guard<std::mutex> lock(state_mutex);
        value = next_candidate.get_str();
    }

    if (!atomic_write(CHECKPOINT_FILE, value + "\n")) {
        std::lock_guard<std::mutex> lock(state_mutex);
        last_error = "Could not safely write prime_checkpoint.dat";
    }
}

static void add_prime(const mpz_class& n) {
    const std::string s = n.get_str();

    {
        std::lock_guard<std::mutex> lock(db_mutex);
        primes_by_digits[s.size()].insert(s);
    }

    save_database();
}

static void load_database() {
    std::ifstream in(DB_FILE);

    if (!in) return;

    const std::string content(
        (std::istreambuf_iterator<char>(in)),
        std::istreambuf_iterator<char>()
    );

    static const std::regex number_re("\"([0-9]+)\"");

    for (
        std::sregex_iterator it(content.begin(), content.end(), number_re), end;
        it != end;
        ++it
    ) {
        const std::string p = (*it)[1].str();

        if (p.empty() || p == "0" || p == "1") continue;

        mpz_class n(p);

        // Sanity-check existing entries.
        if (mpz_probab_prime_p(n.get_mpz_t(), 25) > 0) {
            std::lock_guard<std::mutex> lock(db_mutex);
            primes_by_digits[p.size()].insert(p);
        }
    }
}

static bool read_checkpoint(mpz_class& value) {
    std::ifstream in(CHECKPOINT_FILE);

    if (!in) return false;

    std::string s;
    std::getline(in, s);
    s = trim(s);

    if (s.empty()) return false;

    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }

    mpz_class parsed;

    if (parsed.set_str(s, 10) != 0 || parsed < 2) {
        return false;
    }

    value = parsed;
    return true;
}

static void initialize_state() {
    load_database();

    mpz_class checkpoint;

    if (read_checkpoint(checkpoint)) {
        next_candidate = checkpoint;
        return;
    }

    std::string largest;

    {
        std::lock_guard<std::mutex> lock(db_mutex);
        largest = largest_saved_locked();
    }

    if (largest.empty()) {
        next_candidate = 2;
    } else {
        next_candidate = mpz_class(largest);
        next_candidate += 1;

        if (
            next_candidate > 2 &&
            mpz_even_p(next_candidate.get_mpz_t())
        ) {
            next_candidate += 1;
        }
    }

    save_checkpoint();
}

// 1 = prime
// 0 = composite
// -1 = paused before finishing the candidate
static int exact_prime_test(const mpz_class& n) {
    if (n < 2) return 0;
    if (n == 2) return 1;
    if (mpz_even_p(n.get_mpz_t())) return 0;

    for (
        mpz_class divisor = 3;
        divisor * divisor <= n;
        divisor += 2
    ) {
        if (!running.load()) return -1;

        if (n % divisor == 0) {
            return 0;
        }
    }

    return 1;
}

static void worker_loop() {
    while (!shutting_down.load()) {
        if (!running.load()) {
            std::unique_lock<std::mutex> lock(state_mutex);

            state_cv.wait_for(
                lock,
                std::chrono::milliseconds(200),
                [] {
                    return running.load() || shutting_down.load();
                }
            );

            continue;
        }

        mpz_class candidate;

        {
            std::lock_guard<std::mutex> lock(state_mutex);
            candidate = next_candidate;
        }

        const int result = exact_prime_test(candidate);

        if (result == -1) {
            // Retry this candidate after Resume.
            save_checkpoint();
            continue;
        }

        if (result == 1) {
            add_prime(candidate);
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex);

            next_candidate = candidate + 1;

            if (
                next_candidate > 2 &&
                mpz_even_p(next_candidate.get_mpz_t())
            ) {
                ++next_candidate;
            }
        }

        save_checkpoint();
    }

    save_checkpoint();
}

static std::string json_escape(const std::string& s) {
    std::string out;

    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c >= 0x20) {
            out += static_cast<char>(c);
        }
    }

    return out;
}

static std::string status_json() {
    size_t total = 0;
    size_t largest_digits = 0;

    {
        std::lock_guard<std::mutex> lock(db_mutex);

        for (const auto& item : primes_by_digits) {
            total += item.second.size();
        }

        if (!primes_by_digits.empty()) {
            largest_digits = primes_by_digits.rbegin()->first;
        }
    }

    mpz_class candidate;

    {
        std::lock_guard<std::mutex> lock(state_mutex);
        candidate = next_candidate;
    }

    std::string err;

    {
        std::lock_guard<std::mutex> lock(state_mutex);
        err = last_error;
    }

    std::ostringstream out;

    out
        << "{\"running\":" << (running.load() ? "true" : "false")
        << ",\"total_primes\":" << total
        << ",\"largest_digits\":" << largest_digits
        << ",\"candidate_digits\":" << candidate.get_str().size()
        << ",\"candidate\":\"" << candidate.get_str() << "\""
        << ",\"error\":\"" << json_escape(err) << "\"}";

    return out.str();
}

static std::string biggest_json() {
    std::string p;

    {
        std::lock_guard<std::mutex> lock(db_mutex);
        p = largest_saved_locked();
    }

    if (p.empty()) {
        return "{\"number\":null,\"digits\":0}";
    }

    return
        "{\"number\":\"" + p +
        "\",\"digits\":" + std::to_string(p.size()) + "}";
}

static std::string primes_json() {
    std::ostringstream out;

    out << "{\"groups\":[";

    bool first_group = true;

    {
        std::lock_guard<std::mutex> lock(db_mutex);

        for (const auto& [digits, values] : primes_by_digits) {
            if (!first_group) out << ',';
            first_group = false;

            out
                << "{\"digits\":" << digits
                << ",\"primes\":[";

            bool first = true;

            for (const auto& p : values) {
                if (!first) out << ',';
                first = false;
                out << "\"" << p << "\"";
            }

            out << "]}";
        }
    }

    out << "]}";

    return out.str();
}

static std::string length_json(size_t digits) {
    std::ostringstream out;

    out
        << "{\"digits\":" << digits
        << ",\"primes\":[";

    bool first = true;

    {
        std::lock_guard<std::mutex> lock(db_mutex);

        auto it = primes_by_digits.find(digits);

        if (it != primes_by_digits.end()) {
            for (const auto& p : it->second) {
                if (!first) out << ',';
                first = false;
                out << "\"" << p << "\"";
            }
        }
    }

    out << "]}";

    return out.str();
}

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);

    if (!in) return "";

    return std::string(
        (std::istreambuf_iterator<char>(in)),
        std::istreambuf_iterator<char>()
    );
}

static void send_response(
    socket_t client,
    int code,
    const std::string& type,
    const std::string& body
) {
    std::string reason =
        code == 200 ? "OK" :
        (code == 404 ? "Not Found" : "Bad Request");

    std::ostringstream header;

    header
        << "HTTP/1.1 " << code << ' ' << reason << "\r\n"
        << "Content-Type: " << type << "; charset=utf-8\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n\r\n";

    const std::string h = header.str();

    auto send_all = [&](const char* data, size_t len) {
        size_t sent = 0;

        while (sent < len) {
#ifdef _WIN32
            int n = send(
                client,
                data + sent,
                static_cast<int>(
                    std::min<size_t>(len - sent, 1u << 20)
                ),
                0
            );
#else
            ssize_t n = send(client, data + sent, len - sent, 0);
#endif

            if (n <= 0) break;

            sent += static_cast<size_t>(n);
        }
    };

    send_all(h.data(), h.size());
    send_all(body.data(), body.size());
}

static void handle_client(socket_t client) {
    std::string request;
    char buffer[8192];

#ifdef _WIN32
    int received = recv(client, buffer, sizeof(buffer), 0);
#else
    ssize_t received = recv(client, buffer, sizeof(buffer), 0);
#endif

    if (received <= 0) return;

    request.assign(buffer, static_cast<size_t>(received));

    const size_t line_end = request.find("\r\n");

    if (line_end == std::string::npos) {
        send_response(client, 400, "text/plain", "Bad request");
        return;
    }

    std::istringstream line(request.substr(0, line_end));

    std::string method, path, version;
    line >> method >> path >> version;

    if (method == "GET" && path == "/") {
        std::string html = read_file("prime_dashboard.html");

        if (html.empty()) {
            html =
                "<!doctype html><html><body>"
                "<h2>prime_dashboard.html not found</h2>"
                "<p>Put it beside the C++ executable.</p>"
                "</body></html>";
        }

        send_response(client, 200, "text/html", html);
    }
    else if (method == "GET" && path == "/api/status") {
        send_response(
            client, 200, "application/json", status_json()
        );
    }
    else if (method == "GET" && path == "/api/biggest") {
        send_response(
            client, 200, "application/json", biggest_json()
        );
    }
    else if (method == "GET" && path == "/api/primes") {
        send_response(
            client, 200, "application/json", primes_json()
        );
    }
    else if (
        method == "GET" &&
        path.rfind("/api/length/", 0) == 0
    ) {
        const std::string raw = path.substr(12);

        try {
            size_t used = 0;
            unsigned long long d = std::stoull(raw, &used);

            if (
                used != raw.size() ||
                d == 0 ||
                d > 100000000ULL
            ) {
                throw std::invalid_argument("digits");
            }

            send_response(
                client,
                200,
                "application/json",
                length_json(static_cast<size_t>(d))
            );
        }
        catch (...) {
            send_response(
                client,
                400,
                "application/json",
                "{\"error\":\"Invalid digit length\"}"
            );
        }
    }
    else if (method == "POST" && path == "/api/start") {
        running = true;
        state_cv.notify_all();

        send_response(
            client,
            200,
            "application/json",
            "{\"message\":\"Search started.\"}"
        );
    }
    else if (method == "POST" && path == "/api/stop") {
        running = false;
        save_checkpoint();

        send_response(
            client,
            200,
            "application/json",
            "{\"message\":\"Search paused and checkpoint saved.\"}"
        );
    }
    else {
        send_response(
            client,
            404,
            "application/json",
            "{\"error\":\"Not found\"}"
        );
    }
}

static int run_server() {
#ifdef _WIN32
    WSADATA wsa;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }
#endif

    socket_t server = socket(AF_INET, SOCK_STREAM, 0);

    if (server == INVALID_SOCK) {
        std::cerr << "Could not create server socket\n";
        return 1;
    }

    int reuse = 1;

#ifdef _WIN32
    setsockopt(
        server,
        SOL_SOCKET,
        SO_REUSEADDR,
        reinterpret_cast<const char*>(&reuse),
        sizeof(reuse)
    );
#else
    setsockopt(
        server,
        SOL_SOCKET,
        SO_REUSEADDR,
        &reuse,
        sizeof(reuse)
    );
#endif

    sockaddr_in addr{};

    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (
        bind(
            server,
            reinterpret_cast<sockaddr*>(&addr),
            sizeof(addr)
        ) != 0 ||
        listen(server, 16) != 0
    ) {
        std::cerr
            << "Could not listen on 127.0.0.1:"
            << SERVER_PORT
            << " (is the port already in use?)\n";

        close_socket(server);

#ifdef _WIN32
        WSACleanup();
#endif

        return 1;
    }

    std::cout
        << "Prime dashboard: http://127.0.0.1:"
        << SERVER_PORT << "\n";

    std::cout
        << "Keep this window open. Closing the browser does not stop the search.\n";

    std::cout
        << "Press Ctrl+C to exit the C++ program.\n";

    while (!shutting_down.load()) {
        sockaddr_in client_addr{};

#ifdef _WIN32
        int len = sizeof(client_addr);
#else
        socklen_t len = sizeof(client_addr);
#endif

        socket_t client = accept(
            server,
            reinterpret_cast<sockaddr*>(&client_addr),
            &len
        );

        if (client == INVALID_SOCK) continue;

        handle_client(client);
        close_socket(client);
    }

    close_socket(server);

#ifdef _WIN32
    WSACleanup();
#endif

    return 0;
}

static bool self_test() {
    running = true;

    struct Test {
        const char* n;
        bool prime;
    };

    Test tests[] = {
        {"0", false},
        {"1", false},
        {"2", true},
        {"3", true},
        {"4", false},
        {"9", false},
        {"25", false},
        {"97", true},
        {"101", true},
        {"221", false},
        {"997", true},
        {"1001", false}
    };

    for (const auto& t : tests) {
        mpz_class n(t.n);

        const int got = exact_prime_test(n);

        if (got != (t.prime ? 1 : 0)) {
            std::cerr
                << "SELF-TEST FAILED for "
                << t.n << "\n";

            return false;
        }
    }

    std::cout
        << "SELF-TEST PASSED: "
        << (sizeof(tests) / sizeof(tests[0]))
        << " exact small-number cases.\n";

    return true;
}

int main(int argc, char** argv) {
    if (
        argc > 1 &&
        std::string(argv[1]) == "--self-test"
    ) {
        return self_test() ? 0 : 1;
    }

    initialize_state();

    std::thread worker(worker_loop);

    const int result = run_server();

    shutting_down = true;
    running = false;
    state_cv.notify_all();

    if (worker.joinable()) {
        worker.join();
    }

    return result;
}
