// vrelay: encrypted TCP relay mesh between your own VPS servers.
// A Cloudflare Worker is used only to discover peers; data flows VPS to VPS.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using std::string;
using Clock = std::chrono::steady_clock;

static const int MAX_STREAMS = 2000;
static const int MAX_HOPS = 8;
static const size_t POOL_SIZE = 4;
static const int POOL_MAX_AGE_S = 60;
static const int SERVER_IDLE_S = 120;
static const int PEER_KEEP_S = 600;
static const size_t BUF = 64 * 1024;

struct Peer { string ip; int port; Clock::time_point seen; int state = -1; };
struct Forward { string bind, port, target; std::vector<string> route; };

struct Config {
    string name, worker = "https://vrelay-signal.ziggyapp.com.lk", advertise = "-", secret = "c3590bdd6942b5bae5910f0d2b24946e06ded40d462551018a95c25f1e69c3a6";
    int port = 7700, interval = 30;
    std::vector<Forward> forwards;
    std::set<string> allow;
} cfg;

static unsigned char mesh_key[32];
static SSL_CTX *server_ctx, *client_ctx;
static std::mutex peers_mu;
static std::map<string, Peer> peers;
static std::atomic<int> streams{0};

static void logf(const string &m) {
    char t[32];
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(t, sizeof t, "%F %T", &tmv);
    fprintf(stderr, "%s %s\n", t, m.c_str());
}
[[noreturn]] static void die(const string &m) { logf("error: " + m); exit(1); }

static string hex(const unsigned char *d, size_t n) {
    static const char *h = "0123456789abcdef";
    string s;
    for (size_t i = 0; i < n; i++) { s += h[d[i] >> 4]; s += h[d[i] & 15]; }
    return s;
}
static void hmac256(const void *key, size_t klen, const string &msg, unsigned char out[32]) {
    unsigned int len = 32;
    HMAC(EVP_sha256(), key, (int)klen, (const unsigned char *)msg.data(), msg.size(), out, &len);
}
// Two independent keys: the Worker only ever sees the signaling key,
// so it cannot decrypt traffic or impersonate a node.
static void derive(const string &label, unsigned char out[32]) {
    hmac256(cfg.secret.data(), cfg.secret.size(), "vrelay-v1 " + label, out);
}

// ---------------------------------------------------------------- sockets
static void set_blocking(int fd, bool blocking) {
    int f = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, blocking ? (f & ~O_NONBLOCK) : (f | O_NONBLOCK));
}
static void set_timeout(int fd, int sec) {
    timeval tv{sec, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}
static void tune(int fd) {
    int one = 1, idle = 60, intvl = 15, cnt = 4;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
}
static int dial(const string &host, const string &port, int family = AF_UNSPEC) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0) return -1;
    int fd = -1;
    for (addrinfo *a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        set_blocking(fd, false);
        int r = connect(fd, a->ai_addr, a->ai_addrlen);
        if (r != 0 && errno == EINPROGRESS) {
            pollfd p{fd, POLLOUT, 0};
            int err = 0;
            socklen_t len = sizeof err;
            if (poll(&p, 1, 8000) == 1 &&
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0)
                r = 0;
        }
        if (r == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) { set_blocking(fd, true); tune(fd); }
    return fd;
}
static int listen_on(const string &host, const string &port) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0) die("bad listen address " + host);
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (fd < 0 || bind(fd, res->ai_addr, res->ai_addrlen) != 0 || listen(fd, 512) != 0)
        die("cannot listen on " + host + ":" + port + " (" + strerror(errno) + ")");
    freeaddrinfo(res);
    return fd;
}

// ---------------------------------------------------------------- streams
enum class IO { OK, WANT_READ, WANT_WRITE, CLOSED, FAIL };

struct Conn {
    int fd = -1;
    SSL *ssl = nullptr;
    Clock::time_point born = Clock::now();
    explicit Conn(int f, SSL *s = nullptr) : fd(f), ssl(s) {}
    Conn(const Conn &) = delete;
    ~Conn() {
        if (ssl) SSL_free(ssl);
        if (fd >= 0) close(fd);
    }
    IO from_ssl(int r) {
        switch (SSL_get_error(ssl, r)) {
            case SSL_ERROR_WANT_READ: return IO::WANT_READ;
            case SSL_ERROR_WANT_WRITE: return IO::WANT_WRITE;
            case SSL_ERROR_ZERO_RETURN: return IO::CLOSED;
            default: return IO::FAIL;
        }
    }
    IO read(char *b, size_t n, size_t &got) {
        if (ssl) {
            ERR_clear_error();
            int r = SSL_read(ssl, b, (int)n);
            if (r > 0) { got = r; return IO::OK; }
            return from_ssl(r);
        }
        ssize_t r = recv(fd, b, n, 0);
        if (r > 0) { got = r; return IO::OK; }
        if (r == 0) return IO::CLOSED;
        return (errno == EAGAIN || errno == EINTR) ? IO::WANT_READ : IO::FAIL;
    }
    IO write(const char *b, size_t n, size_t &put) {
        if (ssl) {
            ERR_clear_error();
            int r = SSL_write(ssl, b, (int)n);
            if (r > 0) { put = r; return IO::OK; }
            return from_ssl(r);
        }
        ssize_t r = send(fd, b, n, MSG_NOSIGNAL);
        if (r >= 0) { put = r; return IO::OK; }
        return (errno == EAGAIN || errno == EINTR) ? IO::WANT_WRITE : IO::FAIL;
    }
    // Half-close: tell the other side we are done sending.
    IO finish() {
        if (!ssl) { shutdown(fd, SHUT_WR); return IO::OK; }
        ERR_clear_error();
        int r = SSL_shutdown(ssl);
        return r >= 0 ? IO::OK : from_ssl(r);  // WANT_*: call again later
    }
    // Blocking helpers, used only during setup.
    bool send_all(const string &s) {
        size_t off = 0, put = 0;
        while (off < s.size()) {
            if (write(s.data() + off, s.size() - off, put) != IO::OK) return false;
            off += put;
        }
        return true;
    }
    bool read_line(string &line) {
        line.clear();
        char c;
        size_t got;
        while (line.size() < 1024) {
            if (read(&c, 1, got) != IO::OK) return false;
            if (c == '\n') return true;
            line += c;
        }
        return false;
    }
};
using ConnPtr = std::unique_ptr<Conn>;

// Copy bytes both ways until both directions are closed or one side fails.
static void pump(Conn &a, Conn &b) {
    set_blocking(a.fd, false);
    set_blocking(b.fd, false);
    struct Dir {
        Conn *in, *out;
        std::vector<char> buf = std::vector<char>(BUF);
        size_t len = 0, off = 0;
        bool eof = false, done = false;
    } d[2];
    d[0].in = &a; d[0].out = &b;
    d[1].in = &b; d[1].out = &a;

    while (!(d[0].done && d[1].done)) {
        pollfd p[2] = {{a.fd, 0, 0}, {b.fd, 0, 0}};
        auto want = [&](Conn *c, IO r) {
            p[c == &a ? 0 : 1].events |= (r == IO::WANT_READ ? POLLIN : POLLOUT);
        };
        bool progress = false;
        for (Dir &x : d) {
            if (x.done) continue;
            if (x.len == 0 && !x.eof) {
                size_t got = 0;
                IO r = x.in->read(x.buf.data(), x.buf.size(), got);
                if (r == IO::OK) { x.len = got; x.off = 0; progress = true; }
                else if (r == IO::CLOSED) { x.eof = true; progress = true; }
                else if (r == IO::FAIL) return;
                else want(x.in, r);
            }
            if (x.len > 0) {
                size_t put = 0;
                IO r = x.out->write(x.buf.data() + x.off, x.len, put);
                if (r == IO::OK) { x.off += put; x.len -= put; progress = true; }
                else if (r == IO::WANT_READ || r == IO::WANT_WRITE) want(x.out, r);
                else return;
            }
            if (x.eof && x.len == 0) {
                IO r = x.out->finish();
                if (r == IO::OK) { x.done = true; progress = true; }
                else if (r == IO::WANT_READ || r == IO::WANT_WRITE) want(x.out, r);
                else return;
            }
        }
        if (progress) continue;
        // A socket with nothing to wait for is excluded, so a hang-up cannot spin the loop.
        for (pollfd &q : p) if (q.events == 0) q.fd = -1;
        if (poll(p, 2, -1) < 0 && errno != EINTR) return;
        if ((p[0].revents | p[1].revents) & (POLLERR | POLLNVAL)) return;
    }
}

// ---------------------------------------------------------------- TLS 1.3 with a pre-shared key
static SSL_SESSION *make_session(SSL *ssl) {
    static const unsigned char id[2] = {0x13, 0x01};  // TLS_AES_128_GCM_SHA256
    const SSL_CIPHER *c = SSL_CIPHER_find(ssl, id);
    SSL_SESSION *s = SSL_SESSION_new();
    if (!c || !s || !SSL_SESSION_set1_master_key(s, mesh_key, sizeof mesh_key) ||
        !SSL_SESSION_set_cipher(s, c) || !SSL_SESSION_set_protocol_version(s, TLS1_3_VERSION)) {
        SSL_SESSION_free(s);
        return nullptr;
    }
    return s;
}
static int psk_client(SSL *ssl, const EVP_MD *, const unsigned char **id, size_t *idlen, SSL_SESSION **sess) {
    *sess = make_session(ssl);
    *id = (const unsigned char *)"vrelay";
    *idlen = 6;
    return *sess != nullptr;
}
static int psk_server(SSL *ssl, const unsigned char *id, size_t idlen, SSL_SESSION **sess) {
    *sess = nullptr;
    if (idlen != 6 || memcmp(id, "vrelay", 6) != 0) return 1;
    *sess = make_session(ssl);
    return *sess != nullptr;
}
static void init_tls() {
    server_ctx = SSL_CTX_new(TLS_server_method());
    client_ctx = SSL_CTX_new(TLS_client_method());
    for (SSL_CTX *c : {server_ctx, client_ctx}) {
        if (!c) die("OpenSSL init failed");
        SSL_CTX_set_min_proto_version(c, TLS1_3_VERSION);
        SSL_CTX_set_ciphersuites(c, "TLS_AES_128_GCM_SHA256");
        SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    }
    SSL_CTX_set_psk_find_session_callback(server_ctx, psk_server);
    SSL_CTX_set_num_tickets(server_ctx, 0);
    SSL_CTX_set_psk_use_session_callback(client_ctx, psk_client);
    // No CA is loaded: anything other than a successful PSK handshake is rejected.
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_PEER, nullptr);
}

static bool find_peer(const string &name, Peer &out) {
    std::lock_guard<std::mutex> l(peers_mu);
    auto it = peers.find(name);
    if (it == peers.end()) return false;
    out = it->second;
    return true;
}
static ConnPtr connect_peer(const string &name) {
    Peer p;
    if (!find_peer(name, p)) return nullptr;
    int fd = dial(p.ip, std::to_string(p.port), AF_INET);
    if (fd < 0) return nullptr;
    set_timeout(fd, 10);
    ConnPtr c(new Conn(fd, SSL_new(client_ctx)));
    SSL_set_fd(c->ssl, fd);
    ERR_clear_error();
    if (SSL_connect(c->ssl) != 1 || !SSL_session_reused(c->ssl)) return nullptr;
    return c;
}

// Pre-handshaked connections, so a new stream does not pay for TCP + TLS setup.
static std::mutex pool_mu;
static std::map<string, std::deque<ConnPtr>> pool;

static bool usable(Conn &c) {
    pollfd p{c.fd, POLLIN, 0};
    return poll(&p, 1, 0) == 0 && Clock::now() - c.born < std::chrono::seconds(POOL_MAX_AGE_S);
}
static ConnPtr pool_take(const string &name) {
    std::lock_guard<std::mutex> l(pool_mu);
    auto &q = pool[name];  // also marks this peer as one to keep warm
    while (!q.empty()) {
        ConnPtr c = std::move(q.front());
        q.pop_front();
        if (usable(*c)) return c;
    }
    return nullptr;
}
static void pool_loop() {
    for (;;) {
        std::vector<string> need;
        {
            std::lock_guard<std::mutex> l(pool_mu);
            for (auto &kv : pool) {
                auto &q = kv.second;
                while (!q.empty() && !usable(*q.front())) q.pop_front();
                if (q.size() < POOL_SIZE) need.push_back(kv.first);
            }
        }
        bool added = false;
        for (const string &n : need) {
            ConnPtr c = connect_peer(n);
            if (!c) continue;
            std::lock_guard<std::mutex> l(pool_mu);
            pool[n].push_back(std::move(c));
            added = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(added ? 20 : 500));
    }
}

// Open a stream through route[0] -> route[1] -> ... -> target.
static ConnPtr open_route(const std::vector<string> &route, const string &target, string &err) {
    string rest = "-";
    for (size_t i = 1; i < route.size(); i++) rest = (i == 1 ? route[i] : rest + "," + route[i]);
    for (int attempt = 0; attempt < 2; attempt++) {
        ConnPtr c = attempt == 0 ? pool_take(route[0]) : nullptr;
        bool pooled = c != nullptr;
        if (!c) c = connect_peer(route[0]);
        if (!c) { if (attempt == 0) continue; err = "cannot reach " + route[0]; return nullptr; }
        set_blocking(c->fd, true);
        set_timeout(c->fd, 40);
        string reply;
        if (!c->send_all("OPEN " + rest + " " + target + "\n") || !c->read_line(reply)) {
            if (pooled) continue;  // stale pooled connection: retry with a fresh one
            err = "lost connection to " + route[0];
            return nullptr;
        }
        if (reply != "OK") { err = route[0] + ": " + reply; return nullptr; }
        return c;
    }
    err = "cannot reach " + route[0];
    return nullptr;
}

static std::vector<string> split(const string &s, char sep) {
    std::vector<string> v;
    std::stringstream ss(s);
    string x;
    while (std::getline(ss, x, sep)) if (!x.empty()) v.push_back(x);
    return v;
}
static bool split_hostport(const string &s, string &host, string &port) {
    size_t c = s.rfind(':');
    if (c == string::npos || c == 0 || c + 1 == s.size()) return false;
    host = s.substr(0, c);
    port = s.substr(c + 1);
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    return true;
}
static bool allowed(const string &target, const string &host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1" ||
           cfg.allow.count("any") || cfg.allow.count(target);
}

// An authenticated peer connected to us.
static void serve_peer(int fd) {
    tune(fd);
    set_timeout(fd, 10);
    ConnPtr c(new Conn(fd, SSL_new(server_ctx)));
    SSL_set_fd(c->ssl, fd);
    ERR_clear_error();
    if (SSL_accept(c->ssl) != 1) return;
    set_timeout(fd, SERVER_IDLE_S);
    string line;
    if (!c->read_line(line)) return;
    if (line == "PING") { c->send_all("PONG " + cfg.name + "\n"); return; }

    std::stringstream ss(line);
    string cmd, rest, target;
    ss >> cmd >> rest >> target;
    if (cmd != "OPEN" || target.empty()) { c->send_all("ERR bad request\n"); return; }

    ConnPtr next;
    string err;
    if (rest != "-") {  // middle hop
        auto route = split(rest, ',');
        if (route.empty() || route.size() >= (size_t)MAX_HOPS) { c->send_all("ERR bad route\n"); return; }
        next = open_route(route, target, err);
    } else {            // exit node
        string host, port;
        if (!split_hostport(target, host, port)) err = "bad target";
        else if (!allowed(target, host)) err = "target not allowed on " + cfg.name + " (use --allow)";
        else {
            int t = dial(host, port);
            if (t < 0) err = "cannot connect to " + target;
            else next.reset(new Conn(t));
        }
    }
    if (!next) { logf("refused: " + err); c->send_all("ERR " + err + "\n"); return; }
    if (!c->send_all("OK\n")) return;
    pump(*c, *next);
}

static void serve_local(int fd, Forward f) {
    tune(fd);
    ConnPtr local(new Conn(fd));
    string err;
    ConnPtr up = open_route(f.route, f.target, err);
    if (!up) { logf("forward :" + f.port + " failed: " + err); return; }
    pump(*local, *up);
}

template <class F> static void accept_loop(int lfd, F handler) {
    for (;;) {
        int fd = accept(lfd, nullptr, nullptr);
        if (fd < 0) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); continue; }
        if (streams.load() >= MAX_STREAMS) { close(fd); continue; }
        streams++;
        try {
            std::thread([fd, handler] { handler(fd); streams--; }).detach();
        } catch (const std::system_error &) { close(fd); streams--; }
    }
}

// ---------------------------------------------------------------- signaling (Cloudflare Worker)
struct Url { bool tls; string host, port; };
static Url parse_url(string u) {
    Url r{true, "", "443"};
    if (u.rfind("https://", 0) == 0) u = u.substr(8);
    else if (u.rfind("http://", 0) == 0) { u = u.substr(7); r.tls = false; r.port = "80"; }
    else die("--worker must start with https://");
    u = u.substr(0, u.find('/'));
    size_t c = u.find(':');
    r.host = u.substr(0, c);
    if (c != string::npos) r.port = u.substr(c + 1);
    if (!r.tls && r.host != "127.0.0.1" && r.host != "localhost") die("plain http is allowed only for local testing");
    return r;
}

static bool http_join(string &body_out, string &err) {
    Url u = parse_url(cfg.worker);
    unsigned char skey[32], sig[32];
    derive("signal", skey);
    string ts = std::to_string(time(nullptr));
    string body = cfg.name + " " + std::to_string(cfg.port) + " " + cfg.advertise;
    hmac256(skey, 32, ts + "\n" + body, sig);
    string req = "POST /join HTTP/1.1\r\nHost: " + u.host + "\r\nUser-Agent: vrelay/1\r\n"
                 "Content-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
                 "\r\nX-Ts: " + ts + "\r\nX-Sig: " + hex(sig, 32) + "\r\nConnection: close\r\n\r\n" + body;

    // IPv4 first, so the Worker sees the address other nodes should dial.
    int fd = dial(u.host, u.port, AF_INET);
    if (fd < 0) fd = dial(u.host, u.port);
    if (fd < 0) { err = "cannot connect to worker"; return false; }
    set_timeout(fd, 15);
    ConnPtr c(new Conn(fd));
    std::unique_ptr<SSL_CTX, void (*)(SSL_CTX *)> ctx(nullptr, SSL_CTX_free);
    if (u.tls) {
        ctx.reset(SSL_CTX_new(TLS_client_method()));
        SSL_CTX_set_default_verify_paths(ctx.get());
        for (const char *f : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"})
            if (access(f, R_OK) == 0) SSL_CTX_load_verify_locations(ctx.get(), f, nullptr);
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
        c->ssl = SSL_new(ctx.get());
        SSL_set_fd(c->ssl, fd);
        SSL_set_tlsext_host_name(c->ssl, u.host.c_str());
        SSL_set1_host(c->ssl, u.host.c_str());
        ERR_clear_error();
        if (SSL_connect(c->ssl) != 1) {
            err = string("worker TLS failed: ") + X509_verify_cert_error_string(SSL_get_verify_result(c->ssl));
            return false;
        }
    }
    if (!c->send_all(req)) { err = "send failed"; return false; }
    string res;
    char buf[4096];
    size_t got = 0;
    while (res.size() < 256 * 1024 && c->read(buf, sizeof buf, got) == IO::OK) res.append(buf, got);

    size_t h = res.find("\r\n\r\n");
    if (h == string::npos) { err = "bad response from worker"; return false; }
    string head = res.substr(0, h), data = res.substr(h + 4);
    for (char &ch : head) ch = (char)tolower((unsigned char)ch);
    if (head.find("transfer-encoding: chunked") != string::npos) {
        string out;
        size_t pos = 0;
        for (;;) {
            size_t nl = data.find("\r\n", pos);
            if (nl == string::npos) { err = "truncated response"; return false; }
            size_t n = strtoul(data.c_str() + pos, nullptr, 16);
            if (n == 0) break;
            if (n > data.size() || nl + 2 + n > data.size()) { err = "truncated response"; return false; }
            out.append(data, nl + 2, n);
            pos = nl + 2 + n + 2;
            if (pos > data.size()) { err = "truncated response"; return false; }
        }
        data = out;
    }
    if (head.find(" 200") == string::npos || head.find(" 200") > head.find("\r\n")) {
        err = "worker said: " + res.substr(0, res.find("\r\n")) + " " + data;
        return false;
    }
    body_out = data;
    return true;
}

static void check_peer(const string &name) {
    auto start = Clock::now();
    ConnPtr c = connect_peer(name);
    string reply;
    bool up = c && c->send_all("PING\n") && c->read_line(reply) && reply == "PONG " + name;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    std::lock_guard<std::mutex> l(peers_mu);
    auto it = peers.find(name);
    if (it == peers.end() || it->second.state == (int)up) return;
    it->second.state = up;
    logf("peer " + name + (up ? " UP (" + std::to_string(ms) + " ms connect)" : " DOWN (check firewall/port)"));
}

static void signal_loop() {
    for (;;) {
        string body, err;
        bool ok = http_join(body, err);
        if (!ok) logf("signal: " + err);
        std::vector<string> names;
        {
            std::lock_guard<std::mutex> l(peers_mu);
            std::stringstream ss(body);
            string line;
            while (std::getline(ss, line)) {
                std::stringstream ls(line);
                string n, ip;
                int port = 0;
                if (!(ls >> n >> ip >> port) || n == cfg.name || port < 1 || port > 65535) continue;
                bool fresh = !peers.count(n);
                Peer &p = peers[n];
                if (fresh || p.ip != ip || p.port != port) {
                    logf("discovered " + n + " at " + ip + ":" + std::to_string(port));
                    p.state = -1;
                }
                p.ip = ip;
                p.port = port;
                p.seen = Clock::now();
            }
            // Known peers are kept for a while, so a Worker outage does not break the mesh.
            for (auto it = peers.begin(); it != peers.end();) {
                if (ok && Clock::now() - it->second.seen > std::chrono::seconds(PEER_KEEP_S)) it = peers.erase(it);
                else { names.push_back(it->first); ++it; }
            }
        }
        for (const string &n : names) std::thread(check_peer, n).detach();
        std::this_thread::sleep_for(std::chrono::seconds(ok ? cfg.interval : 5));
    }
}

// ---------------------------------------------------------------- command line
static bool valid_name(const string &n) {
    if (n.empty() || n.size() > 32) return false;
    for (char c : n) if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
    return true;
}
static int to_int(const string &s, int lo, int hi, const string &what) {
    char *end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    if (s.empty() || *end || v < lo || v > hi) die("bad " + what + ": " + s);
    return (int)v;
}
// [bind:]port=hop1[,hop2...]/host:port
static Forward parse_forward(const string &s) {
    Forward f;
    size_t eq = s.find('='), sl = s.find('/', eq == string::npos ? 0 : eq);
    if (eq == string::npos || sl == string::npos) die("bad -L " + s);
    string left = s.substr(0, eq), h, p;
    if (split_hostport(left, h, p)) { f.bind = h; f.port = p; }
    else { f.bind = "127.0.0.1"; f.port = left; }
    to_int(f.port, 1, 65535, "local port");
    f.route = split(s.substr(eq + 1, sl - eq - 1), ',');
    f.target = s.substr(sl + 1);
    if (f.route.empty() || f.route.size() > (size_t)MAX_HOPS || !split_hostport(f.target, h, p) ||
        f.target.find_first_of(" \r\n") != string::npos) die("bad -L " + s);
    for (auto &n : f.route) if (!valid_name(n)) die("bad node name in -L " + s);
    return f;
}
static void usage() {
    puts("vrelay genkey                      create a new mesh secret\n"
         "vrelay signal-key                  print the key to store in the Worker\n"
         "vrelay run --name N [options]\n"
         "  --worker URL         signaling Worker (default: https://vrelay-signal.ziggyapp.com.lk)\n"
         "  --port 7700          port other nodes connect to\n"
         "  --advertise IPV4     public IP (default: as seen by the Worker)\n"
         "  -L [bind:]port=node[,node...]/host:port   forward a local port through the mesh\n"
         "  --allow host:port    let peers exit to this target (repeatable, or 'any')\n"
         "  --interval 30        seconds between Worker check-ins (5-90)\n"
         "  --secret-file PATH   mesh secret (or env VRELAY_SECRET)");
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "genkey") {
        unsigned char k[32];
        if (RAND_bytes(k, 32) != 1) die("random generator failed");
        puts(hex(k, 32).c_str());
        return 0;
    }
    if (cmd != "run" && cmd != "signal-key") { usage(); return cmd.empty() ? 1 : 0; }

    string secret_file;
    for (int i = 2; i < argc; i++) {
        string a = argv[i];
        if (i + 1 >= argc) die("missing value for " + a);
        string v = argv[++i];
        if (a == "--name") cfg.name = v;
        else if (a == "--worker") cfg.worker = v;
        else if (a == "--port") cfg.port = to_int(v, 1, 65535, "port");
        else if (a == "--advertise") cfg.advertise = v;
        else if (a == "--interval") cfg.interval = to_int(v, 5, 90, "interval");
        else if (a == "--secret-file") secret_file = v;
        else if (a == "--allow") cfg.allow.insert(v);
        else if (a == "-L") cfg.forwards.push_back(parse_forward(v));
        else die("unknown option " + a);
    }
    if (!secret_file.empty()) {
        std::ifstream in(secret_file);
        if (!(in >> cfg.secret)) die("cannot read " + secret_file);
    } else if (const char *e = getenv("VRELAY_SECRET")) cfg.secret = e;
    if (cfg.secret.size() < 32) die("secret missing or too short (use: vrelay genkey)");

    if (cmd == "signal-key") {
        unsigned char k[32];
        derive("signal", k);
        puts(hex(k, 32).c_str());
        return 0;
    }
    if (!valid_name(cfg.name)) die("--name is required (letters, digits, - _)");
    if (cfg.advertise != "-") {
        in_addr tmp;
        if (inet_pton(AF_INET, cfg.advertise.c_str(), &tmp) != 1) die("--advertise needs an IPv4 address");
    }
    parse_url(cfg.worker);
    derive("mesh", mesh_key);
    init_tls();

    int lfd = listen_on("0.0.0.0", std::to_string(cfg.port));
    for (const Forward &f : cfg.forwards) {
        int fd = listen_on(f.bind, f.port);
        {
            std::lock_guard<std::mutex> l(pool_mu);
            pool[f.route[0]];
        }
        std::thread([fd, f] { accept_loop(fd, [f](int c) { serve_local(c, f); }); }).detach();
        logf("forward " + f.bind + ":" + f.port + " -> " + f.target);
    }
    logf("node '" + cfg.name + "' listening on port " + std::to_string(cfg.port));
    std::thread(pool_loop).detach();
    std::thread(signal_loop).detach();
    accept_loop(lfd, serve_peer);
}
