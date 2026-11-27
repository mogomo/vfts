// Document store: documents in any order come back by doc_id, missing ids are absent, empty and
// binary texts survive, a doc_id twice is refused, a damaged file is refused, a new file is mapped
// again, and the store goes with the index's cache.
#include "check.h"
#include "../../src/engine/cache.h"
#include "../../src/engine/docstore.h"

#include <algorithm>
#include <fcntl.h>
#include <random>
#include <sys/stat.h>
#include <unistd.h>

using namespace vfts;

static bool exists(const std::string &p) { struct stat st; return ::stat(p.c_str(), &st) == 0; }

int main()
{
    char tmpl[] = "/tmp/vfts_test_docs_XXXXXX";
    const std::string root = ::mkdtemp(tmpl);
    const std::string dir = root + "/idx";
    ::mkdir(dir.c_str(), 0700);

    CHECK(open_docstore(root, "idx") == nullptr);

    // 20,000 documents in random order, ids with gaps and negative ones
    std::mt19937_64 rng(7);
    std::vector<std::int64_t> ids;
    for (int i = 0; i < 20000; ++i) ids.push_back(static_cast<std::int64_t>(i) * 3 - 5000);
    std::shuffle(ids.begin(), ids.end(), rng);
    auto text_of = [](std::int64_t id) {
        if (id % 7 == 0) return std::string();
        std::string t = "document " + std::to_string(id) + " \xd7\x94\xd7\xa1\xd7\xa4\xd7\xa7 ";
        t += std::string(static_cast<std::size_t>((id % 13 + 13) % 13), '\0');
        return t + "|\n\\";
    };
    {
        DocStoreWriter w;
        for (std::int64_t id : ids) w.add(id, text_of(id));
        CHECK_EQ(w.size(), static_cast<std::size_t>(20000));
        w.write(dir, 42);
    }
    auto ds = open_docstore(root, "idx");
    CHECK(ds != nullptr);
    CHECK_EQ(ds->size(), static_cast<std::uint64_t>(20000));
    CHECK_EQ(ds->version(), static_cast<std::int64_t>(42));
    int bad = 0;
    for (std::int64_t id : ids) {
        std::string_view t;
        if (!ds->get(id, t) || std::string(t) != text_of(id)) ++bad;
    }
    CHECK_EQ(bad, 0);
    std::string_view t;
    CHECK(!ds->get(-5001, t));
    CHECK(!ds->get(2, t));                      // between two ids (1 and 4)
    CHECK(!ds->get(3 * 20000 - 5000, t));       // after the last
    CHECK(open_docstore(root, "idx") == ds);    // mapped once

    // a doc_id twice
    {
        DocStoreWriter w;
        w.add(1, "a");
        w.add(2, "b");
        w.add(1, "c");
        CHECK(throws([&] { w.write(dir, 43); }, "twice"));
    }
    CHECK(open_docstore(root, "idx")->version() == 42);   // the old store is still there

    // a new store replaces the old one, and is mapped again; the old mapping stays readable
    {
        DocStoreWriter w;
        w.add(5, "five");
        ::usleep(20000);
        w.write(dir, 44);
    }
    auto ds2 = open_docstore(root, "idx");
    CHECK(ds2 != ds && ds2->version() == 44 && ds2->size() == 1);
    CHECK(ds2->get(5, t) && t == "five");
    CHECK(ds->get(ids[0], t) && std::string(t) == text_of(ids[0]));

    // a damaged file
    {
        const std::string p = dir + "/" + DOCSTORE_FILE;
        const int fd = ::open(p.c_str(), O_WRONLY | O_TRUNC);
        CHECK(fd >= 0);
        CHECK(::write(fd, "VFDOCS1\0garbage", 15) == 15);
        ::close(fd);
        ::usleep(20000);
        CHECK(throws([&] { open_docstore(root, "idx"); }, "document store"));
    }

    // removed with the cache, and on its own
    DocStoreWriter w;
    w.add(9, "nine");
    w.write(dir, 45);
    CHECK(open_docstore(root, "idx") != nullptr);
    remove_docstore(root, "idx");
    CHECK(!exists(dir + "/" + DOCSTORE_FILE));
    w.write(dir, 46);
    drop_cache(root, "idx");
    CHECK(!exists(dir));
    ::rmdir(root.c_str());
    return finish("test_docstore");
}
