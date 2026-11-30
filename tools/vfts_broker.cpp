// vfts_broker: an HTTP front end that batches concurrent searches into vfts.tsearch statements.
//
//   vfts_broker --port 9300 --schema bench [--view snap|live] [--k 10] [--param "mode='stem'"] ...
//                [--bind 127.0.0.1] [--mode sql|serve]
//                sql:   [--sessions 4] [--max-batch 32]
//                serve: [--channels 1] [--workers 0] [--socket /tmp/vfts_broker.<port>.sock]
//                       [--split <address>:<port>]   a split index: tserve on every node of the
//                       subcluster connects to this address of the broker's node; answers merged
//
// Request:  POST /<index>/_search  {"query": "<vfts query>"[, "filter": "<filter>"][, "k": <n>]}   (HTTP/1.1, keep-alive)
// Response: {"took": <ms>, "batch": <queries in the statement>, "hits": [{"id": <doc_id>, "score": <s>}, ...]}
// Request:  POST /<index>/_count   {"query": "<vfts query>"[, "filter": "<filter>"][, "by": "<attribute>"]}
// Response: {"count": <n>}, or with by: {"buckets": [{"value": "<v>", "count": <n>}, ...]}
// filter and by: the index's attributes (README: Attributes).
// Request:  POST /<index>/_search  {..., "fetch": true}  the hits with their text ("body")
// Request:  POST /<index>/_mget    {"ids": [<doc_id>, ...]}  -> {"docs": [{"id": <doc_id>, "body": "<text>"}, ...]}
//           (ids that do not exist are left out)
// Request:  POST /<index>/_doc     {"id": <doc_id>, "body": "<text>"}  -> {"result": "created", ...}
//           a new row of the index's source table, acknowledged after its COPY committed
//           (group commit: [--writers 1] sessions, [--write-batch 4096] documents per COPY)
// Documents in --mode serve come from the index's document store (vfts.refresh_docs; tserve
// requests 3 and 4), in --mode sql from the source table (a statement per batch). With
// --docs direct --cache-dir <dir> (serve), the broker reads _mget's documents from the store
// itself, without a frame to tserve, while one of the user's tserve statements on the index runs
// (the statement is the proof that Vertica accepted the user's access to the index's view), and
// only for an index whose access mode is open. With --docs input (serve), each tserve statement
// reads the source table's documents in the user's own session when it starts (tserve
// docs='input'): no document store needed, current as of the start of the statement, row access
// policies applied; it costs that read at every start and the documents' memory per statement.
//
// Every user gets their own Vertica sessions: the credentials of the request (HTTP Basic) are the
// ones vsql logs in with, so Vertica checks the password, the grants, the access policies and the
// resource pool of that user, and every statement is recorded under that user. Without an
// Authorization header the environment's VSQL_USER / VSQL_PASSWORD are used.
//
// Grouping rule: a request is sent at once when one of the user's sessions for that index is idle.
// While all of them are busy, requests wait, and the next session that becomes free takes all of
// them (up to --max-batch) in one statement (the parameter queries). There is no fixed wait.
// Every statement carries the label vfts_broker.
//
// --mode serve: instead of one statement per batch, each of the user's sessions runs one
// vfts.tserve statement (src/udx/tserve.cpp) that stays open; the broker sends that user's
// searches over a Unix socket (0600, the database's OS user), which the statement connects to with
// a token made for it alone. The statement reads the view when it starts: it answers from that
// snapshot until it ends. Every search is then no SQL statement of its own.
//
// The sessions are vsql processes (stdin / stdout pipes), so the broker needs no client library.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <stdexcept>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../src/engine/docstore.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Config {
    int port = 9300;
    std::string bind = "127.0.0.1";
    std::string schema = "public";
    std::string view = "snap";
    int sessions = 4;
    int max_batch = 32;
    int k = 10;
    std::vector<std::string> params;
    bool serve = false;             // --mode serve: one vfts.tserve statement per session, searches over a channel
    std::string socket_path;        // the channel's Unix socket (serve)
    int channels = 1;               // serve: statements (sessions) per user and index
    int workers = 0;                // serve: search threads per statement (0: one per core)
    int writers = 1;                // _doc: write sessions per user and index (group commit)
    int write_batch = 4096;         // _doc: documents per COPY at most
    bool docs_direct = false;       // serve, --docs direct: _mget read from the document store by the broker itself
    bool docs_input = false;        // serve, --docs input: tserve keeps the source table's documents (docs='input')
    std::string cache_dir;          // --cache-dir: the node cache directory (for --docs direct)
    std::string split_listen;       // serve, --split <address>:<port>: a split index, tserve on every node connects here
} cfg;

// ------------------------------------------------------------------ small helpers

std::string json_escape(const std::string &s)
{
    std::string o;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += static_cast<char>(c);
    }
    return o;
}

// json_escape for long texts: runs without special characters are copied at once
void json_append(std::string &o, const char *s, std::size_t n)
{
    std::size_t run = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        o.append(s + run, i - run);
        run = i + 1;
        if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
        else if (c == '\n') o += "\\n";
        else if (c == '\t') o += "\\t";
        else if (c == '\r') o += "\\r";
        else { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    }
    o.append(s + run, n - run);
}

// The integers of "key": [1, 2, 3] in a flat JSON object, as "1,2,3"; false when there is none.
bool json_ints(const std::string &j, const std::string &key, std::string &out)
{
    const std::string pat = "\"" + key + "\"";
    std::size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    p = j.find('[', p + pat.size());
    const std::size_t e = p == std::string::npos ? p : j.find(']', p);
    if (e == std::string::npos) return false;
    out.clear();
    const char *c = j.c_str() + p + 1, *end = j.c_str() + e;
    while (c < end) {
        char *x;
        const long long v = std::strtoll(c, &x, 10);
        if (x == c) { ++c; continue; }
        if (!out.empty()) out += ',';
        out += std::to_string(v);
        c = x;
    }
    return !out.empty();
}

bool json_true(const std::string &j, const std::string &key)
{
    const std::size_t p = j.find("\"" + key + "\"");
    if (p == std::string::npos) return false;
    const std::size_t c = j.find(':', p);
    const std::size_t v = c == std::string::npos ? c : j.find_first_not_of(" \t\r\n", c + 1);
    return v != std::string::npos && j.compare(v, 4, "true") == 0;
}

void put_utf8(std::string &o, unsigned cp)
{
    if (cp < 0x80) o += static_cast<char>(cp);
    else if (cp < 0x800) { o += static_cast<char>(0xC0 | (cp >> 6)); o += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { o += static_cast<char>(0xE0 | (cp >> 12)); o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); o += static_cast<char>(0x80 | (cp & 0x3F)); }
    else { o += static_cast<char>(0xF0 | (cp >> 18)); o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); o += static_cast<char>(0x80 | (cp & 0x3F)); }
}

// The string value of "key" in a flat JSON object (enough for the request bodies above).
bool json_string(const std::string &j, const std::string &key, std::string &out)
{
    const std::string pat = "\"" + key + "\"";
    std::size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    p = j.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p = j.find('"', p);
    if (p == std::string::npos) return false;
    out.clear();
    for (std::size_t i = p + 1; i < j.size(); ++i) {
        const char c = j[i];
        if (c == '"') return true;
        if (c != '\\') { out += c; continue; }
        if (++i >= j.size()) return false;
        switch (j[i]) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
            if (i + 4 >= j.size()) return false;
            unsigned cp = static_cast<unsigned>(std::strtoul(j.substr(i + 1, 4).c_str(), nullptr, 16));
            i += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < j.size() && j[i + 1] == '\\' && j[i + 2] == 'u') {
                const unsigned lo = static_cast<unsigned>(std::strtoul(j.substr(i + 3, 4).c_str(), nullptr, 16));
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 6;
            }
            put_utf8(out, cp);
            break;
        }
        default: out += j[i];
        }
    }
    return false;
}

std::string base64_decode(const std::string &in)
{
    static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = -8;
    for (char c : in) {
        const std::size_t p = chars.find(c);
        if (p == std::string::npos) break;
        val = (val << 6) + static_cast<int>(p);
        bits += 6;
        if (bits >= 0) { out += static_cast<char>((val >> bits) & 0xFF); bits -= 8; }
    }
    return out;
}

bool safe_name(const std::string &s)
{
    if (s.empty() || s.size() > 128) return false;
    for (char c : s) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
    return true;
}

// ------------------------------------------------------------------ a request waiting for its answer

struct Pending {
    std::string query;          // the query; for a get (op 3) the doc_ids, separated by commas
    int op = 0;                 // 0 search, 1 count, 2 count by, 3 get, 4 search and fetch
    std::string filter, by;
    long k = 0;                 // 0: --k
    // requests with the same options can share one statement
    std::string group() const { return std::to_string(op) + "\x1f" + filter + "\x1f" + by + "\x1f" + std::to_string(k); }
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    int status = 200;
    std::string body;
    void finish(int st, std::string b)
    {
        std::lock_guard<std::mutex> l(mu);
        status = st;
        body = std::move(b);
        done = true;
        cv.notify_one();
    }
    void wait()
    {
        std::unique_lock<std::mutex> l(mu);
        cv.wait(l, [&] { return done; });
    }
};

// ------------------------------------------------------------------ one Vertica session (vsql)

class Session {
    pid_t pid_ = -1;
    FILE *to_ = nullptr, *from_ = nullptr;
    std::uint64_t seq_ = 0;

public:
    Session(const std::string &user, const std::string &password)
    {
        int in[2], out[2];
        if (pipe2(in, O_CLOEXEC) != 0 || pipe2(out, O_CLOEXEC) != 0) throw std::runtime_error("pipe");
        pid_ = fork();
        if (pid_ == 0) {
            dup2(in[0], 0);
            dup2(out[1], 1);
            dup2(out[1], 2);
            close(in[1]);
            close(out[0]);
            if (!user.empty()) { setenv("VSQL_USER", user.c_str(), 1); setenv("VSQL_PASSWORD", password.c_str(), 1); }
            // no ON_ERROR_STOP: vsql takes any value of it (also 0) as on, and would end the session
            // at the first failing statement; errors come on the same pipe, before the marker
            execlp("vsql", "vsql", "-X", "-A", "-t", "-q", "-F", "\t", static_cast<char *>(nullptr));
            _exit(127);
        }
        close(in[0]);
        close(out[1]);
        to_ = fdopen(in[1], "w");
        from_ = fdopen(out[0], "r");
        // first statement: the connection is made (and fails here, not on a request)
        std::vector<std::string> lines;
        if (!run("SELECT 1;", lines) || lines.empty() || lines[0] != "1")
            throw std::runtime_error("vsql login failed" + (lines.empty() ? std::string() : ": " + lines[0]));
    }
    ~Session()
    {
        if (to_) fclose(to_);
        if (from_) fclose(from_);
        if (pid_ > 0) { kill(pid_, SIGTERM); waitpid(pid_, nullptr, 0); }
    }

    // Runs one statement; the output lines (rows, or error messages) up to the marker.
    bool run(const std::string &sql, std::vector<std::string> &lines)
    {
        lines.clear();
        const std::string mark = "@@vfb" + std::to_string(++seq_);
        if (std::fputs(sql.c_str(), to_) < 0 || std::fprintf(to_, "\n\\echo %s\n", mark.c_str()) < 0 || std::fflush(to_) != 0) return false;
        char *buf = nullptr;
        std::size_t cap = 0;
        ssize_t n;
        while ((n = getline(&buf, &cap, from_)) >= 0) {
            std::string l(buf, static_cast<std::size_t>(n));
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            if (l == mark) { std::free(buf); return true; }
            lines.push_back(std::move(l));
        }
        std::free(buf);
        return false;
    }
};

// ------------------------------------------------------------------ the sessions of one user for one index

// What one HTTP connection keeps of the direct reads (--docs direct), so that a read takes no
// lock shared with the other connections: checked again every 200 ms.
struct DirectCache {
    std::shared_ptr<const vfts::DocStore> store;
    Clock::time_point checked{};
    int status = 200;
    std::string why;
};

class Lane {
public:
    virtual ~Lane() = default;
    virtual std::string error() = 0;
    virtual void submit(const std::shared_ptr<Pending> &p) = 0;
    // --docs direct: answers a get (ids separated by commas) at once; false when the lane does not read directly
    virtual bool direct_get(const std::string &, DirectCache &, int &, std::string &) { return false; }
};

std::string sql_lit(const std::string &s)
{
    std::string o = "'";
    for (char c : s) { if (c == '\'') o += "''"; else o += c; }
    return o + "'";
}

// --mode sql: statements of vfts.tsearch with the parameter queries
class SqlLane : public Lane {
    std::string index_, user_, password_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::shared_ptr<Pending>> queue_;
    std::vector<std::thread> threads_;
    std::atomic<int> ready_{0};
    std::string error_;

    static std::string lit(const std::string &s)
    {
        std::string o = "'";
        for (char c : s) { if (c == '\'') o += "''"; else o += c; }
        return o + "'";
    }

    // the source table of the index and its columns, from vfts.indexes (readable by every user)
    std::string src_, idc_, txc_;
    bool source(Session &s)
    {
        if (!src_.empty()) return true;
        std::vector<std::string> lines;
        if (!s.run("SELECT source_table, id_col, text_col FROM vfts.indexes WHERE index_name = " + lit(index_) + ";", lines)) return false;
        for (const std::string &l : lines) {
            const std::size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
            if (b == std::string::npos) continue;
            src_ = l.substr(0, a); idc_ = l.substr(a + 1, b - a - 1); txc_ = l.substr(b + 1);
        }
        return !src_.empty();
    }
    // the text as one output line: backslash, newline, tab and carriage return escaped in SQL ...
    std::string esc_col(const std::string &c) const
    {
        // (a cast first: Vertica sizes each REPLACE for the worst case, and four of them on a
        // LONG VARCHAR(32000000) would exceed its 32 MB limit; texts up to 2 MB are kept whole)
        return "REPLACE(REPLACE(REPLACE(REPLACE((" + c + ")::LONG VARCHAR(2000000), E'\\\\', E'\\\\\\\\'), E'\\n', E'\\\\n'), E'\\t', E'\\\\t'), E'\\r', E'\\\\r')";
    }
    // ... and back, into JSON
    static void unesc_json(std::string &o, const std::string &s, std::size_t from)
    {
        std::string raw;
        raw.reserve(s.size() - from);
        for (std::size_t i = from; i < s.size(); ++i) {
            if (s[i] != '\\' || i + 1 == s.size()) { raw += s[i]; continue; }
            const char n = s[++i];
            raw += n == 'n' ? '\n' : n == 't' ? '\t' : n == 'r' ? '\r' : n;
        }
        json_append(o, raw.data(), raw.size());
    }

    // gets (op 3: one statement with every id of the batch) and searches with their documents
    // (op 4: tsearch joined to the source table); false when the session ended
    bool documents(Session &s, std::vector<std::shared_ptr<Pending>> &batch)
    {
        std::vector<std::string> lines;
        const auto fail_all = [&](int st, const std::string &e) { for (auto &p : batch) p->finish(st, "{\"error\": \"" + json_escape(e) + "\"}"); };
        if (!source(s)) { fail_all(500, "index " + index_ + " not found in vfts.indexes"); return true; }
        const Pending &b0 = *batch[0];
        std::string sql;
        if (b0.op == 3) {
            std::string ids;
            for (auto &p : batch) ids += (ids.empty() ? "" : ",") + p->query;
            sql = "SELECT /*+LABEL(vfts_broker)*/ " + idc_ + ", " + esc_col(txc_) + " FROM " + src_ + " WHERE " + idc_ + " IN (" + ids + ");";
        } else {
            std::string qs;
            for (std::size_t i = 0; i < batch.size(); ++i) {
                std::string q = batch[i]->query;
                for (char &c : q) if (c == '\n' || c == '\t' || c == '\r') c = ' ';
                qs += std::to_string(i) + "\t" + q + "\n";
            }
            // the hits are the inner side of the join (SYNTACTIC_JOIN: the right one), so that
            // Vertica does not build its hash table from the source table (README: tmatch)
            sql = "SELECT /*+LABEL(vfts_broker), SYNTACTIC_JOIN*/ r.qid, r.doc_id, r.score, " + esc_col("d." + txc_) + " FROM " + src_ +
                  " d JOIN (SELECT vfts.tsearch(* USING PARAMETERS index=" + lit(index_) + ", queries=" + lit(qs) + ", k=" + std::to_string(b0.k ? b0.k : cfg.k);
            if (!b0.filter.empty()) sql += ", filter=" + lit(b0.filter);
            for (const std::string &p : cfg.params) if (p.rfind("k=", 0) != 0) sql += ", " + p;
            sql += ") OVER() FROM " + cfg.schema + "." + index_ + "_" + cfg.view + ") r ON d." + idc_ + " = r.doc_id ORDER BY r.qid, r.rank;";
        }
        const bool ok = s.run(sql, lines);
        std::string err;
        std::map<std::string, std::size_t> row_of;          // get: doc_id -> line
        std::vector<std::string> hits(batch.size());
        for (std::size_t li = 0; li < lines.size(); ++li) {
            const std::string &l = lines[li];
            const std::size_t a = l.find('\t');
            if (a == std::string::npos) { if (err.empty() && !l.empty()) err = l; continue; }
            if (b0.op == 3) { row_of[l.substr(0, a)] = li; continue; }
            const std::size_t b = l.find('\t', a + 1), c = b == std::string::npos ? b : l.find('\t', b + 1);
            if (c == std::string::npos) { if (err.empty()) err = l; continue; }
            const std::size_t qi = std::strtoull(l.c_str(), nullptr, 10);
            if (qi >= batch.size()) continue;
            std::string &h = hits[qi];
            if (!h.empty()) h += ", ";
            h += "{\"id\": " + l.substr(a + 1, b - a - 1) + ", \"score\": " + l.substr(b + 1, c - b - 1) + ", \"body\": \"";
            unesc_json(h, l, c + 1);
            h += "\"}";
        }
        if (!ok) err = "the Vertica session ended";
        if (!err.empty()) { fail_all(err.find("ERROR") != std::string::npos ? 400 : 500, err); return ok; }
        for (std::size_t i = 0; i < batch.size(); ++i) {
            if (b0.op == 4) { batch[i]->finish(200, "{\"batch\": " + std::to_string(batch.size()) + ", \"hits\": [" + hits[i] + "]}"); continue; }
            std::string body = "{\"batch\": " + std::to_string(batch.size()) + ", \"docs\": [";
            bool first = true;
            const char *p = batch[i]->query.c_str();
            while (*p) {
                char *e;
                const long long id = std::strtoll(p, &e, 10);
                if (e == p) break;
                p = *e ? e + 1 : e;
                auto it = row_of.find(std::to_string(id));
                if (it == row_of.end()) continue;
                const std::string &l = lines[it->second];
                body += std::string(first ? "" : ", ") + "{\"id\": " + std::to_string(id) + ", \"body\": \"";
                unesc_json(body, l, l.find('\t') + 1);
                body += "\"}";
                first = false;
            }
            batch[i]->finish(200, body + "]}");
        }
        return true;
    }

    void serve(int no)
    {
        std::unique_ptr<Session> s;
        try { s.reset(new Session(user_, password_)); }
        catch (const std::exception &e) {
            std::lock_guard<std::mutex> l(mu_);
            error_ = e.what();
        }
        ++ready_;
        cv_.notify_all();
        std::vector<std::string> lines;
        for (;;) {
            std::vector<std::shared_ptr<Pending>> batch;
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [&] { return !queue_.empty(); });
                const std::string g = queue_.front()->group();
                for (auto it = queue_.begin(); it != queue_.end() && batch.size() < static_cast<std::size_t>(cfg.max_batch);) {
                    if ((*it)->group() == g) { batch.push_back(*it); it = queue_.erase(it); }
                    else ++it;
                }
            }
            if (!s) { for (auto &p : batch) p->finish(503, "{\"error\": \"" + json_escape(error_) + "\"}"); continue; }
            if (batch[0]->op >= 3) {
                if (!documents(*s, batch)) { std::fprintf(stderr, "session %d of %s ended; reconnecting\n", no, index_.c_str()); try { s.reset(new Session(user_, password_)); } catch (...) { s.reset(); } }
                continue;
            }
            std::string qs;
            for (std::size_t i = 0; i < batch.size(); ++i) {
                std::string q = batch[i]->query;
                for (char &c : q) if (c == '\n' || c == '\t' || c == '\r') c = ' ';
                qs += std::to_string(i) + "\t" + q + "\n";
            }
            const Pending &b0 = *batch[0];
            const char *cols = b0.op == 0 ? "qid, doc_id, score" : b0.op == 1 ? "qid, count" : "qid, value, count";
            std::string sql = std::string("SELECT /*+LABEL(vfts_broker)*/ ") + cols + " FROM (SELECT vfts." + (b0.op == 0 ? "tsearch" : "tcount") +
                              "(* USING PARAMETERS index=" + lit(index_) + ", queries=" + lit(qs);
            if (b0.op == 0) sql += ", k=" + std::to_string(b0.k ? b0.k : cfg.k);
            if (!b0.filter.empty()) sql += ", filter=" + lit(b0.filter);
            if (b0.op == 2) sql += ", by=" + lit(b0.by);
            for (const std::string &p : cfg.params) if (b0.op == 0 || p.rfind("k=", 0) != 0) sql += ", " + p;
            sql += ") OVER() FROM " + cfg.schema + "." + index_ + "_" + cfg.view + ") r;";
            const auto t0 = Clock::now();
            const bool ok = s->run(sql, lines);
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            std::vector<std::string> hits(batch.size());
            std::string err;
            for (const std::string &l : lines) {
                const std::size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
                if (a == std::string::npos || (b0.op != 1 && b == std::string::npos)) { if (err.empty() && !l.empty()) err = l; continue; }
                const std::size_t qi = std::strtoull(l.c_str(), nullptr, 10);
                if (qi >= batch.size()) continue;
                std::string &h = hits[qi];
                if (b0.op == 1) { h = l.substr(a + 1); continue; }
                if (!h.empty()) h += ", ";
                if (b0.op == 0) h += "{\"id\": " + l.substr(a + 1, b - a - 1) + ", \"score\": " + l.substr(b + 1) + "}";
                else h += "{\"value\": \"" + json_escape(l.substr(a + 1, b - a - 1)) + "\", \"count\": " + l.substr(b + 1) + "}";
            }
            if (!ok) err = "the Vertica session ended";
            char took[64];
            std::snprintf(took, sizeof took, "%.3f", ms);
            for (std::size_t i = 0; i < batch.size(); ++i) {
                if (!err.empty()) batch[i]->finish(err.find("ERROR") != std::string::npos ? 400 : 500, "{\"error\": \"" + json_escape(err) + "\"}");
                else if (b0.op == 0) batch[i]->finish(200, std::string("{\"took\": ") + took + ", \"batch\": " + std::to_string(batch.size()) + ", \"hits\": [" + hits[i] + "]}");
                else if (b0.op == 1) batch[i]->finish(200, std::string("{\"took\": ") + took + ", \"batch\": " + std::to_string(batch.size()) + ", \"count\": " + (hits[i].empty() ? "0" : hits[i]) + "}");
                else batch[i]->finish(200, std::string("{\"took\": ") + took + ", \"batch\": " + std::to_string(batch.size()) + ", \"buckets\": [" + hits[i] + "]}");
            }
            if (!ok) { std::fprintf(stderr, "session %d of %s ended; reconnecting\n", no, index_.c_str()); try { s.reset(new Session(user_, password_)); } catch (...) { s.reset(); } }
        }
    }

public:
    SqlLane(std::string index, std::string user, std::string password)
        : index_(std::move(index)), user_(std::move(user)), password_(std::move(password))
    {
        for (int i = 0; i < cfg.sessions; ++i) threads_.emplace_back([this, i] { serve(i); });
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait(l, [&] { return ready_.load() == cfg.sessions; });
    }
    // the sessions live as long as the broker
    ~SqlLane() override { for (auto &t : threads_) t.detach(); }

    std::string error() override { std::lock_guard<std::mutex> l(mu_); return error_; }

    void submit(const std::shared_ptr<Pending> &p) override
    {
        {
            std::lock_guard<std::mutex> l(mu_);
            queue_.push_back(p);
        }
        cv_.notify_one();
    }
};

// ------------------------------------------------------------------ --mode serve

// The Unix socket the tserve statements connect to; a statement presents its one-time token. For a
// split index (--split) also a TCP address: the statement runs on every node of the subcluster,
// and each node's part connects with the same token, so a token is expected that many times.
class Acceptor {
    int fd_ = -1, tcp_ = -1;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<std::string, std::vector<int>> arrived_;   // token -> connections
    std::map<std::string, std::size_t> expected_;       // token -> connections still to come

    void accept_loop(int lfd, bool tcp)
    {
        std::thread([this, lfd, tcp] {
            for (;;) {
                const int c = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
                if (c < 0) continue;
                if (tcp) { const int one = 1; ::setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }
                std::thread([this, c] { hello(c); }).detach();
            }
        }).detach();
    }

public:
    void start()
    {
        ::unlink(cfg.socket_path.c_str());
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::snprintf(a.sun_path, sizeof a.sun_path, "%s", cfg.socket_path.c_str());
        if (::bind(fd_, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0 || ::listen(fd_, 64) != 0) { std::perror("unix socket"); std::exit(1); }
        ::chmod(cfg.socket_path.c_str(), 0600);      // only the database's OS user (the broker runs as it)
        accept_loop(fd_, false);
        if (!cfg.split_listen.empty()) {
            const std::size_t c = cfg.split_listen.rfind(':');
            std::string host = cfg.split_listen.substr(0, c), port = cfg.split_listen.substr(c + 1);
            if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
            addrinfo hints{}, *ai = nullptr;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | AI_PASSIVE;
            if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &ai) != 0 || !ai) { std::fprintf(stderr, "--split %s: not a numeric address and port\n", cfg.split_listen.c_str()); std::exit(2); }
            tcp_ = ::socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
            const int one = 1;
            ::setsockopt(tcp_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            if (tcp_ < 0 || ::bind(tcp_, ai->ai_addr, ai->ai_addrlen) != 0 || ::listen(tcp_, 256) != 0) { std::perror("--split"); std::exit(1); }
            ::freeaddrinfo(ai);
            accept_loop(tcp_, true);
        }
    }
    void expect(const std::string &token, std::size_t n = 1) { std::lock_guard<std::mutex> l(mu_); expected_[token] = n; }
    void forget(const std::string &token)
    {
        std::lock_guard<std::mutex> l(mu_);
        expected_.erase(token);
        auto it = arrived_.find(token);
        if (it != arrived_.end()) { for (int c : it->second) ::close(c); arrived_.erase(it); }
    }
    // the n connections that presented token, or fewer after the timeout (the caller forgets them)
    std::vector<int> wait(const std::string &token, std::size_t n, int seconds)
    {
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait_for(l, std::chrono::seconds(seconds), [&] { return arrived_[token].size() >= n; });
        std::vector<int> c = arrived_[token];
        if (c.size() >= n) { arrived_.erase(token); expected_.erase(token); }
        return c;
    }

private:
    void hello(int c)
    {
        std::string line;
        char ch;
        while (line.size() < 300 && ::recv(c, &ch, 1, 0) == 1 && ch != '\n') line += ch;
        static const std::string kHello = "VFTS1 ";   // tserve.cpp sends kHello + token
        const std::string tok = line.rfind(kHello, 0) == 0 ? line.substr(kHello.size()) : std::string();
        std::lock_guard<std::mutex> l(mu_);
        auto it = tok.empty() ? expected_.end() : expected_.find(tok);
        if (it == expected_.end() || it->second == 0) { ::close(c); return; }   // unknown or used token
        --it->second;
        arrived_[tok].push_back(c);
        cv_.notify_all();
    }
} acceptor;

std::string random_token()
{
    unsigned char b[24];
    FILE *f = std::fopen("/dev/urandom", "rb");
    if (!f || std::fread(b, 1, sizeof b, f) != sizeof b) { if (f) std::fclose(f); throw std::runtime_error("no /dev/urandom"); }
    std::fclose(f);
    std::string t;
    char h[3];
    for (unsigned char x : b) { std::snprintf(h, sizeof h, "%02x", x); t += h; }
    return t;
}

// One tserve statement in one session: requests are frames on its channel, answered in any order.
// For a split index (--split) the statement runs on every node of the session's subcluster: each
// node's part has its own connection, every request goes to all of them, and their answers are
// merged into one (hits: the best k by score, then doc_id; counts: added up).
class Channel {
    std::unique_ptr<Session> s_;
    std::vector<int> fds_;
    std::mutex wmu_, mu_;
    struct Gather {
        std::shared_ptr<Pending> p;
        std::vector<std::string> parts;     // per connection: its answer after the id (i32 n, then the items)
        std::size_t got = 0;
    };
    std::map<std::uint32_t, Gather> waiting_;
    std::uint32_t next_ = 0;
    std::vector<std::thread> readers_;
    std::thread stmt_;
    std::atomic<bool> alive_{false};
    std::string error_;

    void fail_all(const std::string &why)
    {
        std::map<std::uint32_t, Gather> w;
        {
            std::lock_guard<std::mutex> l(mu_);
            w.swap(waiting_);
            if (error_.empty()) error_ = why;
        }
        for (auto &x : w) x.second.p->finish(503, "{\"error\": \"" + json_escape(why) + "\"}");
    }

    // One answer as tserve writes it: n (negative: an error message follows) and the items.
    static void deliver(Pending &p, std::int32_t n, const char *d, std::size_t dl)
    {
        if (n < 0) {
            p.finish(400, "{\"error\": \"" + json_escape(std::string(d, dl)) + "\"}");
        } else if (p.op >= 3) {
            // documents: (i64 doc_id, f32 score, u32 length, text)
            std::string body = p.op == 3 ? "{\"docs\": [" : "{\"hits\": [";
            std::size_t q = 0;
            char item[96];
            for (std::int32_t i = 0; i < n && q + 16 <= dl; ++i) {
                std::int64_t doc;
                float sc;
                std::uint32_t tl;
                std::memcpy(&doc, d + q, 8);
                std::memcpy(&sc, d + q + 8, 4);
                std::memcpy(&tl, d + q + 12, 4);
                if (p.op == 3) std::snprintf(item, sizeof item, "%s{\"id\": %lld, \"body\": \"", i ? ", " : "", static_cast<long long>(doc));
                else std::snprintf(item, sizeof item, "%s{\"id\": %lld, \"score\": %.9g, \"body\": \"", i ? ", " : "", static_cast<long long>(doc), static_cast<double>(sc));
                body += item;
                json_append(body, d + q + 16, tl);
                body += "\"}";
                q += 16 + tl;
            }
            p.finish(200, body + "]}");
        } else if (p.op != 0) {
            // buckets: (u64 count, u16 length, value)
            std::string body = p.op == 1 ? "{\"count\": " : "{\"buckets\": [";
            std::size_t q = 0;
            for (std::int32_t i = 0; i < n && q + 10 <= dl; ++i) {
                std::uint64_t c;
                std::uint16_t vl;
                std::memcpy(&c, d + q, 8);
                std::memcpy(&vl, d + q + 8, 2);
                const std::string v(d + q + 10, std::min<std::size_t>(vl, dl - q - 10));
                q += 10 + vl;
                if (p.op == 1) body += std::to_string(c);
                else body += std::string(i ? ", " : "") + "{\"value\": \"" + json_escape(v) + "\", \"count\": " + std::to_string(c) + "}";
            }
            if (p.op == 1 && n == 0) body += "0";
            body += p.op == 1 ? "}" : "]}";
            p.finish(200, std::move(body));
        } else {
            std::string body = "{\"hits\": [";
            char item[96];
            for (std::int32_t i = 0; i < n && 12 * static_cast<std::size_t>(i) + 12 <= dl; ++i) {
                std::int64_t doc;
                float sc;
                std::memcpy(&doc, d + 12 * static_cast<std::size_t>(i), 8);
                std::memcpy(&sc, d + 12 * static_cast<std::size_t>(i) + 8, 4);
                std::snprintf(item, sizeof item, "%s{\"id\": %lld, \"score\": %.9g}", i ? ", " : "", static_cast<long long>(doc), static_cast<double>(sc));
                body += item;
            }
            body += "]}";
            p.finish(200, std::move(body));
        }
    }

    // The answers of every node to one request as one answer (one node: its own).
    static void merge_deliver(Gather &g)
    {
        Pending &p = *g.p;
        auto n_of = [](const std::string &a) { std::int32_t n = 0; if (a.size() >= 4) std::memcpy(&n, a.data(), 4); return n; };
        if (g.parts.size() == 1) { deliver(p, n_of(g.parts[0]), g.parts[0].data() + 4, g.parts[0].size() - 4); return; }
        for (const std::string &a : g.parts)
            if (n_of(a) < 0) { deliver(p, n_of(a), a.data() + 4, a.size() - 4); return; }      // a node's error
        if (p.op == 0) {
            std::vector<std::pair<std::int64_t, float>> hits;
            for (const std::string &a : g.parts)
                for (std::int32_t i = 0; i < n_of(a) && 4 + 12 * static_cast<std::size_t>(i) + 12 <= a.size(); ++i) {
                    std::int64_t doc;
                    float sc;
                    std::memcpy(&doc, a.data() + 4 + 12 * static_cast<std::size_t>(i), 8);
                    std::memcpy(&sc, a.data() + 4 + 12 * static_cast<std::size_t>(i) + 8, 4);
                    hits.emplace_back(doc, sc);
                }
            // the order of one node with everything: score, then doc_id (search.cpp)
            std::sort(hits.begin(), hits.end(), [](const auto &x, const auto &y) { return x.second != y.second ? x.second > y.second : x.first < y.first; });
            const std::size_t k = static_cast<std::size_t>(p.k > 0 ? p.k : cfg.k);
            if (hits.size() > k) hits.resize(k);
            std::string items;
            for (const auto &h : hits) { items.append(reinterpret_cast<const char *>(&h.first), 8); items.append(reinterpret_cast<const char *>(&h.second), 4); }
            deliver(p, static_cast<std::int32_t>(hits.size()), items.data(), items.size());
        } else if (p.op == 1) {
            std::uint64_t total = 0;
            for (const std::string &a : g.parts)
                if (n_of(a) > 0 && a.size() >= 12) { std::uint64_t c; std::memcpy(&c, a.data() + 4, 8); total += c; }
            std::string items(reinterpret_cast<const char *>(&total), 8);
            items.append(2, '\0');
            deliver(p, 1, items.data(), items.size());
        } else {
            p.finish(400, "{\"error\": \"not served for a split index in this version (counts by a value, gets, fetch)\"}");
        }
    }

    void read_loop(std::size_t j)
    {
        const int fd = fds_[j];
        std::string buf;
        char tmp[65536];
        for (;;) {
            const ssize_t r = ::recv(fd, tmp, sizeof tmp, 0);
            if (r <= 0) break;
            buf.append(tmp, static_cast<std::size_t>(r));
            std::size_t at = 0;
            while (buf.size() - at >= 12) {
                std::uint32_t len, id;
                std::memcpy(&len, buf.data() + at, 4);
                if (buf.size() - at < 4 + static_cast<std::size_t>(len)) break;
                std::memcpy(&id, buf.data() + at + 4, 4);
                Gather done;
                bool complete = false;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    auto it = waiting_.find(id);
                    if (it != waiting_.end()) {
                        it->second.parts[j] = buf.substr(at + 8, len - 4);
                        if (++it->second.got == fds_.size()) { done = std::move(it->second); waiting_.erase(it); complete = true; }
                    }
                }
                if (complete) merge_deliver(done);
                at += 4 + len;
            }
            buf.erase(0, at);
        }
        alive_ = false;
        for (int f : fds_) ::shutdown(f, SHUT_RDWR);       // one part ended: the whole statement ends
        fail_all("the vfts.tserve statement ended");
    }

public:
    Channel(const std::string &index, const std::string &user, const std::string &password)
    {
        s_.reset(new Session(user, password));
        const bool split = !cfg.split_listen.empty();
        std::string from = cfg.schema + "." + index + "_" + cfg.view;
        if (cfg.docs_input) {
            // the view's rows and the source table's documents ('S' rows), read in this user's session
            std::vector<std::string> lines;
            s_->run("SELECT source_table, id_col, text_col FROM vfts.indexes WHERE index_name = " + sql_lit(index) + ";", lines);
            std::string src, idc, txc;
            for (const std::string &l : lines) {
                const std::size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
                if (b != std::string::npos) { src = l.substr(0, a); idc = l.substr(a + 1, b - a - 1); txc = l.substr(b + 1); }
            }
            if (src.empty()) throw std::runtime_error("index " + index + " not found in vfts.indexes");
            from = "(SELECT * FROM " + from + " UNION ALL SELECT NULL, NULL, " + idc + ", " + txc + ", NULL, 'S', NULL FROM " + src + ") v";
        }
        // a split index: the nodes of this session's subcluster (vfts.tnode runs on each of them)
        std::string nodes;
        std::size_t parts = 1;
        if (split) {
            std::vector<std::string> lines;
            s_->run("SELECT node_name FROM (SELECT vfts.tnode(k) OVER(PARTITION NODES) FROM vfts.probe) n ORDER BY 1;", lines);
            for (const std::string &l : lines) if (!l.empty() && l.find("ERROR") == std::string::npos) nodes += (nodes.empty() ? "" : ",") + l;
            parts = static_cast<std::size_t>(std::count(nodes.begin(), nodes.end(), ',')) + (nodes.empty() ? 0 : 1);
            if (parts == 0) throw std::runtime_error("--split: the nodes of this session's subcluster could not be read");
        }
        const std::string token = random_token();
        acceptor.expect(token, parts);
        const std::string endpoint = split ? "tcp:" + cfg.split_listen : cfg.socket_path;
        std::string sql = "SELECT /*+LABEL(vfts_broker_serve)*/ served FROM (SELECT vfts.tserve(" + std::string(split ? "r.*" : "*") +
                          " USING PARAMETERS index=" + sql_lit(index) + ", endpoint=" + sql_lit(endpoint) + ", token=" + sql_lit(token) +
                          ", workers=" + std::to_string(cfg.workers) + ", k=" + std::to_string(cfg.k) + (cfg.docs_input ? ", docs='input'" : "") +
                          (split ? ", split_nodes=" + sql_lit(nodes) : "");
        for (const std::string &p : cfg.params) sql += ", " + p;
        // split: every node reads the view's rows (broadcast to the one row per node of vfts.tnode;
        // SYNTACTIC_JOIN keeps that row the inner side, as the loads do, docs/design.md)
        if (split)
            sql += ") OVER(PARTITION NODES) FROM (SELECT /*+SYNTACTIC_JOIN*/ s.* FROM " + from + " s CROSS JOIN /*+DISTRIB(B,L)*/ "
                   "(SELECT vfts.tnode(k) OVER(PARTITION NODES) FROM vfts.probe) p) r) x;";
        else
            sql += ") OVER() FROM " + from + ") r;";
        // the statement runs until the channel closes; its output (or its error) comes at the end
        stmt_ = std::thread([this, sql] {
            std::vector<std::string> lines;
            s_->run(sql, lines);
            std::string err;
            for (const std::string &l : lines) if (l.find("ERROR") != std::string::npos) { err = l; break; }
            std::lock_guard<std::mutex> l(mu_);
            if (error_.empty()) error_ = err.empty() ? "the vfts.tserve statement ended" : err;
        });
        fds_ = acceptor.wait(token, parts, cfg.docs_input ? 1800 : 60);     // --docs input: the statement reads every document first
        if (fds_.size() < parts) {
            for (int f : fds_) ::shutdown(f, SHUT_RDWR);
            acceptor.forget(token);
            fds_.clear();
            stmt_.detach();
            std::lock_guard<std::mutex> l(mu_);
            throw std::runtime_error(error_.empty() ? "vfts.tserve did not connect (" + std::to_string(parts) + " part(s) expected)" : error_);
        }
        alive_ = true;
        for (std::size_t j = 0; j < fds_.size(); ++j) readers_.emplace_back([this, j] { read_loop(j); });
    }
    ~Channel()
    {
        for (int f : fds_) ::shutdown(f, SHUT_RDWR);
        for (auto &t : readers_) if (t.joinable()) t.join();
        if (stmt_.joinable()) stmt_.join();
        for (int f : fds_) ::close(f);
    }

    bool alive() const { return alive_; }
    std::string error() { std::lock_guard<std::mutex> l(mu_); return error_; }

    void submit(const std::shared_ptr<Pending> &p)
    {
        if (fds_.size() > 1 && p->op >= 2) {      // their answers cannot be merged here yet
            p->finish(400, "{\"error\": \"not served for a split index in this version (counts by a value, gets, fetch)\"}");
            return;
        }
        std::uint32_t id;
        {
            std::lock_guard<std::mutex> l(mu_);
            if (!alive_) { p->finish(503, "{\"error\": \"" + json_escape(error_) + "\"}"); return; }
            id = next_++;
            Gather &g = waiting_[id];
            g.p = p;
            g.parts.assign(fds_.size(), std::string());
        }
        std::string payload;
        if (p->op == 0 && p->filter.empty() && p->k == 0) {
            payload = p->query;
        } else {
            // options before the query (src/udx/tserve.cpp)
            payload.push_back('\0');
            payload.push_back(static_cast<char>(p->op));
            const std::uint32_t k = static_cast<std::uint32_t>(p->k);
            payload.append(reinterpret_cast<const char *>(&k), 4);
            for (const std::string *x : {&p->filter, &p->by}) {
                const std::uint16_t l = static_cast<std::uint16_t>(x->size());
                payload.append(reinterpret_cast<const char *>(&l), 2);
                payload += *x;
            }
            payload += p->query;
        }
        std::string f(8, '\0');
        const std::uint32_t len = static_cast<std::uint32_t>(4 + payload.size());
        std::memcpy(&f[0], &len, 4);
        std::memcpy(&f[4], &id, 4);
        f += payload;
        std::lock_guard<std::mutex> l(wmu_);
        for (int fd : fds_) {       // the same request to every part (one part unless the index is split)
            std::size_t off = 0;
            while (off < f.size()) {
                const ssize_t w = ::send(fd, f.data() + off, f.size() - off, MSG_NOSIGNAL);
                if (w <= 0) { ::shutdown(fd, SHUT_RDWR); return; }      // its reader fails the waiting requests
                off += static_cast<std::size_t>(w);
            }
        }
    }
};

class ServeLane : public Lane {
    std::string index_, user_, password_;
    std::mutex mu_;
    std::vector<std::unique_ptr<Channel>> ch_;
    std::atomic<std::uint64_t> rr_{0};
    std::string error_;
    // --docs direct: the document store, read by the broker for this user while one of the user's
    // tserve statements on the index runs (Vertica accepted the user's login and SELECT on the
    // index's view for it, as for every search), and only for an index whose access mode is open
    bool direct_ = false;
    std::shared_ptr<const vfts::DocStore> store_;
    Clock::time_point store_checked_{};

    // the store, mapped again when the file changed (checked once a second)
    std::shared_ptr<const vfts::DocStore> store()
    {
        std::lock_guard<std::mutex> l(mu_);
        const auto now = Clock::now();
        if (!store_ || now - store_checked_ > std::chrono::seconds(1)) {
            store_ = vfts::open_docstore(cfg.cache_dir, index_);
            store_checked_ = now;
        }
        return store_;
    }

    bool authorized(std::string &why)
    {
        std::lock_guard<std::mutex> l(mu_);
        for (auto &c : ch_) if (c->alive()) return true;
        // no running statement: start one again (it checks the user's access again)
        try { ch_[0].reset(new Channel(index_, user_, password_)); return true; }
        catch (const std::exception &e) { why = e.what(); return false; }
    }

public:
    ServeLane(std::string index, std::string user, std::string password)
        : index_(std::move(index)), user_(std::move(user)), password_(std::move(password))
    {
        try {
            for (int i = 0; i < cfg.channels; ++i) ch_.emplace_back(new Channel(index_, user_, password_));
            if (cfg.docs_direct) {
                Session s(user_, password_);
                std::vector<std::string> lines;
                s.run("SELECT COALESCE(access, 'open') FROM vfts.indexes WHERE index_name = " + sql_lit(index_) + ";", lines);
                direct_ = !lines.empty() && lines[0] == "open";
            }
        } catch (const std::exception &e) { error_ = e.what(); }
    }
    std::string error() override { std::lock_guard<std::mutex> l(mu_); return error_; }
    bool direct_get(const std::string &ids, DirectCache &c, int &status, std::string &body) override
    {
        if (!direct_) return false;
        const auto now = Clock::now();
        if (now - c.checked > std::chrono::milliseconds(200)) {
            c.checked = now;
            c.why.clear();
            c.status = 200;
            if (!authorized(c.why)) c.status = 503;
            else {
                try { c.store = store(); } catch (const std::exception &e) { c.status = 500; c.why = e.what(); }
                if (c.status == 200 && !c.store) { c.status = 400; c.why = "index " + index_ + " has no document store: run CALL vfts.refresh_docs('" + index_ + "')"; }
            }
        }
        status = c.status;
        if (status != 200) { body = "{\"error\": \"" + json_escape(c.why) + "\"}"; return true; }
        body = "{\"docs\": [";
        bool first = true;
        const char *q = ids.c_str();
        while (*q) {
            char *e;
            const long long id = std::strtoll(q, &e, 10);
            if (e == q) break;
            q = *e ? e + 1 : e;
            std::string_view t;
            if (!c.store->get(id, t)) continue;
            char item[64];
            std::snprintf(item, sizeof item, "%s{\"id\": %lld, \"body\": \"", first ? "" : ", ", id);
            body += item;
            json_append(body, t.data(), t.size());
            body += "\"}";
            first = false;
        }
        body += "]}";
        return true;
    }
    void submit(const std::shared_ptr<Pending> &p) override
    {
        Channel *c;
        {
            std::lock_guard<std::mutex> l(mu_);
            const std::size_t i = rr_++ % ch_.size();
            if (!ch_[i]->alive()) {     // the statement ended (canceled, node restart): a new one
                try { ch_[i].reset(new Channel(index_, user_, password_)); }
                catch (const std::exception &e) { p->finish(503, "{\"error\": \"" + json_escape(e.what()) + "\"}"); return; }
            }
            c = ch_[i].get();
        }
        c->submit(p);
    }
};

// POST /<index>/_doc: new documents, written into the index's source table with group commit.
// Each of the user's write sessions (--writers) takes every document that waits (up to
// --write-batch) into one COPY, which commits; while it runs, the next documents wait for the next
// COPY. A document is acknowledged after its COPY committed: from then on it is searchable through
// the index's live view (and in the index after the next refresh). Vertica checks the user's
// INSERT privilege on the table; rejected rows fail the whole COPY (ABORT ON ERROR).
struct Write {
    long long id = 0;
    std::string body;
    std::shared_ptr<Pending> done;
};

class WriteLane {
    std::string index_, user_, password_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Write> queue_;
    std::vector<std::thread> threads_;
    std::atomic<int> ready_{0};
    std::string error_, src_, idc_, txc_;

    static void copy_field(std::string &o, const std::string &s)
    {
        // COPY's default delimiter | and escape \: a backslash before |, \ and line breaks
        for (char c : s) {
            if (c == '|' || c == '\\' || c == '\n' || c == '\r') o += '\\';
            o += c;
        }
    }

    void serve(int no)
    {
        std::unique_ptr<Session> s;
        try {
            s.reset(new Session(user_, password_));
            std::vector<std::string> lines;
            if (s->run("SELECT source_table, id_col, text_col FROM vfts.indexes WHERE index_name = " + sql_lit(index_) + ";", lines))
                for (const std::string &l : lines) {
                    const std::size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
                    if (b == std::string::npos) continue;
                    std::lock_guard<std::mutex> g(mu_);
                    src_ = l.substr(0, a); idc_ = l.substr(a + 1, b - a - 1); txc_ = l.substr(b + 1);
                }
            std::lock_guard<std::mutex> g(mu_);
            if (src_.empty()) error_ = "index " + index_ + " not found in vfts.indexes";
        } catch (const std::exception &e) {
            std::lock_guard<std::mutex> l(mu_);
            error_ = e.what();
        }
        ++ready_;
        cv_.notify_all();
        std::vector<std::string> lines;
        for (;;) {
            std::vector<Write> batch;
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [&] { return !queue_.empty(); });
                while (!queue_.empty() && batch.size() < static_cast<std::size_t>(cfg.write_batch)) {
                    batch.push_back(std::move(queue_.front()));
                    queue_.pop_front();
                }
            }
            if (!s || !error_.empty()) { for (auto &w : batch) w.done->finish(503, "{\"error\": \"" + json_escape(error_) + "\"}"); continue; }
            std::string sql = "COPY " + src_ + " (" + idc_ + ", " + txc_ + ") FROM STDIN DELIMITER '|' ABORT ON ERROR;\n";
            for (const Write &w : batch) {
                sql += std::to_string(w.id) + "|";
                copy_field(sql, w.body);
                sql += "\n";
            }
            sql += "\\.";
            const auto t0 = Clock::now();
            const bool ok = s->run(sql, lines);
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            std::string err;
            for (const std::string &l : lines) if (l.find("ERROR") != std::string::npos) { err = l; break; }
            if (!ok) err = "the Vertica session ended";
            char took[64];
            std::snprintf(took, sizeof took, "%.3f", ms);
            for (Write &w : batch) {
                if (!err.empty()) w.done->finish(400, "{\"error\": \"" + json_escape(err) + "\"}");
                else w.done->finish(200, std::string("{\"result\": \"created\", \"id\": ") + std::to_string(w.id) + ", \"took\": " + took +
                                             ", \"batch\": " + std::to_string(batch.size()) + "}");
            }
            if (!ok) { std::fprintf(stderr, "write session %d of %s ended; reconnecting\n", no, index_.c_str()); try { s.reset(new Session(user_, password_)); } catch (...) { s.reset(); } }
        }
    }

public:
    WriteLane(std::string index, std::string user, std::string password)
        : index_(std::move(index)), user_(std::move(user)), password_(std::move(password))
    {
        for (int i = 0; i < cfg.writers; ++i) threads_.emplace_back([this, i] { serve(i); });
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait(l, [&] { return ready_.load() == cfg.writers; });
    }
    ~WriteLane() { for (auto &t : threads_) t.detach(); }
    std::string error() { std::lock_guard<std::mutex> l(mu_); return error_; }
    void submit(Write w)
    {
        {
            std::lock_guard<std::mutex> l(mu_);
            queue_.push_back(std::move(w));
        }
        cv_.notify_one();
    }
};

std::mutex lanes_mu;
std::map<std::string, std::unique_ptr<Lane>> lanes;     // key: user \x01 password \x01 index
std::map<std::string, std::unique_ptr<WriteLane>> write_lanes;

WriteLane *write_lane_for(const std::string &user, const std::string &password, const std::string &index)
{
    const std::string key = user + '\x01' + password + '\x01' + index;
    std::lock_guard<std::mutex> l(lanes_mu);
    auto it = write_lanes.find(key);
    if (it == write_lanes.end()) it = write_lanes.emplace(key, std::unique_ptr<WriteLane>(new WriteLane(index, user, password))).first;
    return it->second.get();
}

Lane *lane_for(const std::string &user, const std::string &password, const std::string &index)
{
    const std::string key = user + '\x01' + password + '\x01' + index;
    std::lock_guard<std::mutex> l(lanes_mu);
    auto it = lanes.find(key);
    if (it == lanes.end()) {
        Lane *l = cfg.serve ? static_cast<Lane *>(new ServeLane(index, user, password)) : static_cast<Lane *>(new SqlLane(index, user, password));
        it = lanes.emplace(key, std::unique_ptr<Lane>(l)).first;
    }
    return it->second.get();
}

// ------------------------------------------------------------------ HTTP

void reply(int fd, int status, const std::string &body)
{
    const char *text = status == 200 ? "OK" : status == 400 ? "Bad Request" : status == 401 ? "Unauthorized" : status == 404 ? "Not Found" : status == 503 ? "Service Unavailable" : "Internal Server Error";
    std::string r = "HTTP/1.1 " + std::to_string(status) + " " + text + "\r\nContent-Type: application/json\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\nConnection: keep-alive\r\n\r\n" + body;
    std::size_t off = 0;
    while (off < r.size()) {
        const ssize_t w = ::send(fd, r.data() + off, r.size() - off, MSG_NOSIGNAL);
        if (w <= 0) return;
        off += static_cast<std::size_t>(w);
    }
}

void connection(int fd)
{
    std::string buf;
    char tmp[65536];
    std::string lane_key;
    Lane *lane_c = nullptr;
    DirectCache dcache;
    for (;;) {
        std::size_t he;
        while ((he = buf.find("\r\n\r\n")) == std::string::npos) {
            const ssize_t r = ::recv(fd, tmp, sizeof tmp, 0);
            if (r <= 0) { ::close(fd); return; }
            buf.append(tmp, static_cast<std::size_t>(r));
        }
        const std::string head = buf.substr(0, he);
        std::string lower = head;
        for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::size_t len = 0;
        const std::size_t cl = lower.find("content-length:");
        if (cl != std::string::npos) len = std::strtoull(lower.c_str() + cl + 15, nullptr, 10);
        while (buf.size() < he + 4 + len) {
            const ssize_t r = ::recv(fd, tmp, sizeof tmp, 0);
            if (r <= 0) { ::close(fd); return; }
            buf.append(tmp, static_cast<std::size_t>(r));
        }
        const std::string body = buf.substr(he + 4, len);
        buf.erase(0, he + 4 + len);
        // request line: POST /<index>/_search HTTP/1.1
        const std::size_t sp1 = head.find(' '), sp2 = head.find(' ', sp1 + 1);
        const std::string path = sp1 == std::string::npos ? "" : head.substr(sp1 + 1, sp2 - sp1 - 1);
        const std::size_t sl = path.find('/', 1);
        const std::string index = sl == std::string::npos ? "" : path.substr(1, sl - 1);
        const std::string action = sl == std::string::npos ? "" : path.substr(sl + 1);
        if (!safe_name(index) || (action != "_search" && action != "_count" && action != "_mget" && action != "_doc")) {
            reply(fd, 404, "{\"error\": \"POST /<index>/_search, _count, _mget or _doc\"}");
            continue;
        }
        std::string probe;
        if (action == "_count" && !json_string(body, "query", probe)) { reply(fd, 200, "{\"count\": 0}"); continue; }      // connection check of a load generator
        std::string user, password;
        const std::size_t au = lower.find("\r\nauthorization: basic ");
        if (au != std::string::npos) {
            const std::size_t s = au + 23, e = head.find("\r\n", s);
            const std::string up = base64_decode(head.substr(s, e == std::string::npos ? std::string::npos : e - s));
            const std::size_t c = up.find(':');
            if (c == std::string::npos) { reply(fd, 401, "{\"error\": \"bad credentials\"}"); continue; }
            user = up.substr(0, c);
            password = up.substr(c + 1);
        }
        auto p = std::make_shared<Pending>();
        if (action == "_doc") {     // a new document: {"id": <doc_id>, "body": "<text>"}
            Write w;
            const std::size_t ip = body.find("\"id\"");
            const std::size_t ic = ip == std::string::npos ? ip : body.find(':', ip);
            char *e = nullptr;
            if (ic != std::string::npos) w.id = std::strtoll(body.c_str() + ic + 1, &e, 10);
            if (ic == std::string::npos || e == body.c_str() + ic + 1 || !json_string(body, "body", w.body)) {
                reply(fd, 400, "{\"error\": \"body: {\\\"id\\\": <doc_id>, \\\"body\\\": \\\"...\\\"}\"}");
                continue;
            }
            WriteLane *wl = write_lane_for(user, password, index);
            const std::string werr = wl->error();
            if (!werr.empty()) { reply(fd, 401, "{\"error\": \"" + json_escape(werr) + "\"}"); continue; }
            w.done = p;
            wl->submit(std::move(w));
            p->wait();
            reply(fd, p->status, p->body);
            continue;
        }
        if (action == "_mget") {    // documents by id: {"ids": [1, 2, 3]}
            if (!json_ints(body, "ids", p->query)) { reply(fd, 400, "{\"error\": \"body: {\\\"ids\\\": [<doc_id>, ...]}\"}"); continue; }
            p->op = 3;
        } else if (!json_string(body, "query", p->query)) { reply(fd, 400, "{\"error\": \"body: {\\\"query\\\": \\\"...\\\"}\"}"); continue; }
        if (action == "_search" && json_true(body, "fetch")) p->op = 4;
        json_string(body, "filter", p->filter);
        if (action == "_count") p->op = json_string(body, "by", p->by) ? 2 : 1;
        else if (json_string(body, "by", p->by)) { reply(fd, 400, "{\"error\": \"by: POST /<index>/_count\"}"); continue; }
        {
            const std::size_t kp = body.find("\"k\"");
            if (kp != std::string::npos) {
                const std::size_t c = body.find(':', kp);
                p->k = c == std::string::npos ? -1 : std::strtol(body.c_str() + c + 1, nullptr, 10);
                if (p->k < 1 || p->k > 1000000) { reply(fd, 400, "{\"error\": \"k must be 1 to 1000000\"}"); continue; }
            }
        }
        if (p->filter.size() > 65000 || p->by.size() > 64) { reply(fd, 400, "{\"error\": \"filter or by too long\"}"); continue; }
        // the lane of this connection's last request, without the lock of the lane map
        const std::string key = user + '\x01' + password + '\x01' + index;
        if (key != lane_key || !lane_c) {
            lane_c = lane_for(user, password, index);
            lane_key = key;
            dcache = DirectCache();
            const std::string err = lane_c->error();
            if (!err.empty()) { lane_c = nullptr; reply(fd, 401, "{\"error\": \"" + json_escape(err) + "\"}"); continue; }
        }
        Lane *lane = lane_c;
        if (p->op == 3) {
            int st;
            std::string out;
            if (lane->direct_get(p->query, dcache, st, out)) { reply(fd, st, out); continue; }
        }
        lane->submit(p);
        p->wait();
        reply(fd, p->status, p->body);
    }
}

const char *opt(int argc, char **argv, const char *name, const char *def)
{
    for (int i = 1; i + 1 < argc; ++i) if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}

} // namespace

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    cfg.port = std::atoi(opt(argc, argv, "--port", "9300"));
    cfg.bind = opt(argc, argv, "--bind", "127.0.0.1");
    cfg.schema = opt(argc, argv, "--schema", "public");
    cfg.view = opt(argc, argv, "--view", "snap");
    cfg.sessions = std::max(1, std::atoi(opt(argc, argv, "--sessions", "4")));
    cfg.max_batch = std::max(1, std::atoi(opt(argc, argv, "--max-batch", "32")));
    cfg.k = std::max(1, std::atoi(opt(argc, argv, "--k", "10")));
    for (int i = 1; i + 1 < argc; ++i) if (std::strcmp(argv[i], "--param") == 0) cfg.params.push_back(argv[i + 1]);
    const std::string mode = opt(argc, argv, "--mode", "sql");
    if (mode != "sql" && mode != "serve") { std::fprintf(stderr, "--mode sql|serve\n"); return 2; }
    cfg.serve = mode == "serve";
    cfg.channels = std::max(1, std::atoi(opt(argc, argv, "--channels", "1")));
    cfg.workers = std::max(0, std::atoi(opt(argc, argv, "--workers", "0")));
    cfg.writers = std::max(1, std::atoi(opt(argc, argv, "--writers", "1")));
    cfg.write_batch = std::max(1, std::atoi(opt(argc, argv, "--write-batch", "4096")));
    const std::string docs_mode = opt(argc, argv, "--docs", "store");
    if (docs_mode != "store" && docs_mode != "direct" && docs_mode != "input" && docs_mode != "serve") { std::fprintf(stderr, "--docs store|direct|input\n"); return 2; }
    cfg.docs_direct = docs_mode == "direct";
    cfg.docs_input = docs_mode == "input";
    if (cfg.docs_input && !cfg.serve) { std::fprintf(stderr, "--docs input needs --mode serve\n"); return 2; }
    cfg.cache_dir = opt(argc, argv, "--cache-dir", "");
    cfg.split_listen = opt(argc, argv, "--split", "");
    if (!cfg.split_listen.empty() && (!cfg.serve || cfg.docs_input || cfg.docs_direct || cfg.split_listen.rfind(':') == std::string::npos)) {
        std::fprintf(stderr, "--split <numeric address>:<port> needs --mode serve (and not --docs input or direct)\n");
        return 2;
    }
    if (cfg.docs_direct && (!cfg.serve || cfg.cache_dir.empty() || cfg.cache_dir[0] != '/')) {
        std::fprintf(stderr, "--docs direct needs --mode serve and --cache-dir <the node cache directory>\n");
        return 2;
    }
    cfg.socket_path = opt(argc, argv, "--socket", ("/tmp/vfts_broker." + std::to_string(cfg.port) + ".sock").c_str());
    if (cfg.serve) acceptor.start();
    if (!safe_name(cfg.schema) || (cfg.view != "snap" && cfg.view != "live")) { std::fprintf(stderr, "bad --schema or --view\n"); return 2; }
    const int ls = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(cfg.port));
    ::inet_pton(AF_INET, cfg.bind.c_str(), &a.sin_addr);
    if (::bind(ls, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0 || ::listen(ls, 256) != 0) { std::perror("bind"); return 1; }
    if (cfg.serve)
        std::fprintf(stderr, "vfts_broker on %s:%d, schema %s, view %s, mode serve: %d tserve statement(s) per user and index, channel %s\n",
                     cfg.bind.c_str(), cfg.port, cfg.schema.c_str(), cfg.view.c_str(), cfg.channels, cfg.socket_path.c_str());
    else
        std::fprintf(stderr, "vfts_broker on %s:%d, schema %s, view %s, mode sql: %d sessions per user and index, batches up to %d\n",
                     cfg.bind.c_str(), cfg.port, cfg.schema.c_str(), cfg.view.c_str(), cfg.sessions, cfg.max_batch);
    for (;;) {
        const int fd = ::accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) continue;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        std::thread(connection, fd).detach();
    }
}
