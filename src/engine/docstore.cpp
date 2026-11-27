#include "docstore.h"
#include "cache.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <numeric>
#include <stdexcept>

namespace vfts {

namespace {

const char MAGIC[8] = {'V', 'F', 'D', 'O', 'C', 'S', '1', '\0'};
const std::size_t HEADER = 32;

std::string store_dir(const std::string &cache_dir, const std::string &index)
{
    if (!valid_index_name(index)) throw std::runtime_error("index name '" + index + "' is not valid");
    if (cache_dir.empty() || cache_dir[0] != '/') throw std::runtime_error("cache_dir must be an absolute path");
    return cache_dir + "/" + index;
}

[[noreturn]] void sys_fail(const std::string &what)
{
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

void write_all(int fd, const void *p, std::size_t n, const std::string &tmp)
{
    const char *c = static_cast<const char *>(p);
    while (n) {
        const ssize_t w = ::write(fd, c, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            const int e = errno;
            ::close(fd);
            ::unlink(tmp.c_str());
            errno = e;
            sys_fail("cannot write " + tmp);
        }
        c += w;
        n -= static_cast<std::size_t>(w);
    }
}

} // namespace

void DocStoreWriter::add(std::int64_t doc_id, std::string_view text)
{
    ids_.push_back(doc_id);
    off_.push_back(text_.size());
    text_.append(text.data(), text.size());
}

void DocStoreWriter::write(const std::string &dir, std::int64_t version)
{
    const std::size_t n = ids_.size();
    std::vector<std::uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return ids_[a] < ids_[b]; });
    for (std::size_t i = 1; i < n; ++i)
        if (ids_[order[i]] == ids_[order[i - 1]]) throw std::runtime_error("doc_id " + std::to_string(ids_[order[i]]) + " is in the table twice");
    // lengths in arrival order
    std::vector<std::uint64_t> len(n);
    for (std::size_t i = 0; i < n; ++i) len[i] = (i + 1 < n ? off_[i + 1] : text_.size()) - off_[i];
    std::vector<std::int64_t> ids(n);
    std::vector<std::uint64_t> off(n + 1);
    off[0] = 0;
    for (std::size_t i = 0; i < n; ++i) {
        ids[i] = ids_[order[i]];
        off[i + 1] = off[i] + len[order[i]];
    }
    static std::atomic<unsigned> counter{0};
    const std::string tmp = dir + "/" + DOCSTORE_FILE + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(counter++);
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) sys_fail("cannot create " + tmp);
    char h[HEADER];
    const std::uint64_t nn = n, tb = text_.size();
    std::memcpy(h, MAGIC, 8);
    std::memcpy(h + 8, &nn, 8);
    std::memcpy(h + 16, &tb, 8);
    std::memcpy(h + 24, &version, 8);
    write_all(fd, h, HEADER, tmp);
    write_all(fd, ids.data(), n * 8, tmp);
    write_all(fd, off.data(), (n + 1) * 8, tmp);
    // the text in doc_id order, in large writes
    std::string buf;
    buf.reserve(8u << 20);
    for (std::size_t i = 0; i < n; ++i) {
        buf.append(text_, off_[order[i]], len[order[i]]);
        if (buf.size() >= (8u << 20)) { write_all(fd, buf.data(), buf.size(), tmp); buf.clear(); }
    }
    write_all(fd, buf.data(), buf.size(), tmp);
    if (::fsync(fd) != 0) { const int e = errno; ::close(fd); ::unlink(tmp.c_str()); errno = e; sys_fail("cannot sync " + tmp); }
    ::close(fd);
    if (::rename(tmp.c_str(), (dir + "/" + DOCSTORE_FILE).c_str()) != 0) { const int e = errno; ::unlink(tmp.c_str()); errno = e; sys_fail("cannot rename " + tmp); }
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
}

DocStore::DocStore(const std::string &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) sys_fail("cannot open " + path);
    struct stat st{};
    if (::fstat(fd, &st) != 0) { ::close(fd); sys_fail("cannot stat " + path); }
    len_ = static_cast<std::size_t>(st.st_size);
    if (len_ < HEADER) { ::close(fd); throw std::runtime_error(path + ": not a document store"); }
    void *m = ::mmap(nullptr, len_, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (m == MAP_FAILED) sys_fail("cannot map " + path);
    base_ = static_cast<const char *>(m);
    std::uint64_t tb;
    std::memcpy(&n_, base_ + 8, 8);
    std::memcpy(&tb, base_ + 16, 8);
    std::memcpy(&version_, base_ + 24, 8);
    if (std::memcmp(base_, MAGIC, 8) != 0 || n_ > (len_ - HEADER) / 16 || HEADER + n_ * 16 + 8 + tb != len_) {
        ::munmap(const_cast<char *>(base_), len_);
        base_ = nullptr;
        throw std::runtime_error(path + ": damaged document store (run CALL vfts.refresh_docs)");
    }
    ids_ = reinterpret_cast<const std::int64_t *>(base_ + HEADER);
    off_ = reinterpret_cast<const std::uint64_t *>(base_ + HEADER + n_ * 8);
    text_ = base_ + HEADER + n_ * 16 + 8;
    ::madvise(const_cast<char *>(base_), len_, MADV_RANDOM);
}

DocStore::~DocStore()
{
    if (base_) ::munmap(const_cast<char *>(base_), len_);
}

bool DocStore::get(std::int64_t doc_id, std::string_view &text) const
{
    const std::int64_t *e = ids_ + n_;
    const std::int64_t *it = std::lower_bound(ids_, e, doc_id);
    if (it == e || *it != doc_id) return false;
    const std::size_t i = static_cast<std::size_t>(it - ids_);
    text = std::string_view(text_ + off_[i], off_[i + 1] - off_[i]);
    return true;
}

namespace {

struct Mapped {
    std::shared_ptr<const DocStore> store;
    std::int64_t mtime_ns = 0;
    std::uint64_t ino = 0;
};
std::mutex mu;
std::map<std::string, Mapped> mapped;

} // namespace

std::shared_ptr<const DocStore> open_docstore(const std::string &cache_dir, const std::string &index)
{
    const std::string path = store_dir(cache_dir, index) + "/" + DOCSTORE_FILE;
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return nullptr;
    const std::int64_t mt = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    std::lock_guard<std::mutex> l(mu);
    Mapped &m = mapped[path];
    if (!m.store || m.mtime_ns != mt || m.ino != st.st_ino) {
        m.store = std::make_shared<const DocStore>(path);
        m.mtime_ns = mt;
        m.ino = st.st_ino;
    }
    return m.store;
}

void remove_docstore(const std::string &cache_dir, const std::string &index)
{
    const std::string path = store_dir(cache_dir, index) + "/" + DOCSTORE_FILE;
    ::unlink(path.c_str());
    std::lock_guard<std::mutex> l(mu);
    mapped.erase(path);
}

} // namespace vfts
