// The document store of an index: a copy of every document's text in the node cache, by doc_id,
// so that a served search returns its hits with their text, and a document is read by its id,
// without a SQL statement per request (the counterpart of a search engine's _source, or of a
// document database's documents).
//
// File <cache_dir>/<index>/docs_store.vfd (little endian):
//   magic "VFDOCS1\0", u64 n, u64 text_bytes, i64 version,
//   i64 doc_id[n] (ascending, unique), u64 offset[n + 1] (into the text), text bytes
// Written once by vfts.refresh_docs (src/udx/tdocs.cpp) and memory-mapped by the readers: the
// operating system keeps the parts that are read in its file cache, shared by every statement.
#ifndef VFTS_ENGINE_DOCSTORE_H
#define VFTS_ENGINE_DOCSTORE_H

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace vfts {

const char *const DOCSTORE_FILE = "docs_store.vfd";

// Collects documents and writes the file. Documents may come in any order; a doc_id given twice
// is an error (the source table's doc_id must be unique).
class DocStoreWriter {
public:
    void add(std::int64_t doc_id, std::string_view text);
    std::size_t size() const { return ids_.size(); }
    // Sorts by doc_id and writes the file atomically (temporary name, fsync, rename).
    void write(const std::string &dir, std::int64_t version);

private:
    std::vector<std::int64_t> ids_;
    std::vector<std::uint64_t> off_;    // start of each document in text_, in arrival order
    std::string text_;
};

class DocStore {
public:
    // Maps the file; throws when it is missing or damaged.
    explicit DocStore(const std::string &path);
    ~DocStore();
    DocStore(const DocStore &) = delete;
    DocStore &operator=(const DocStore &) = delete;

    std::uint64_t size() const { return n_; }
    std::int64_t version() const { return version_; }
    // The text of a document; false when the store has no such doc_id.
    bool get(std::int64_t doc_id, std::string_view &text) const;

private:
    const char *base_ = nullptr;
    std::size_t len_ = 0;
    std::uint64_t n_ = 0;
    std::int64_t version_ = 0;
    const std::int64_t *ids_ = nullptr;
    const std::uint64_t *off_ = nullptr;
    const char *text_ = nullptr;
};

// The store of an index on this node (mapped once per process, mapped again when the file
// changed); null when the index has none.
std::shared_ptr<const DocStore> open_docstore(const std::string &cache_dir, const std::string &index);

// Removes the store of an index from this node.
void remove_docstore(const std::string &cache_dir, const std::string &index);

} // namespace vfts

#endif
