// Reading the postings of one term of a segment: documents in docno order, their tf and their
// positions. Blocks of 128 documents are decoded when first touched; positions are decoded only
// for documents that ask for them (phrase and proximity checks).
//
// Reading ahead: the node cache is mapped with MADV_RANDOM (cache.cpp), so a page that is not in
// memory is read alone, never with the kernel's read-around. Instead a list asks the kernel for
// its own bytes: when it opens, the start of its metadata and of its blocks (at most
// PREFETCH_WINDOW each, never past the list's end; nothing for a list under PREFETCH_MIN), then
// the next window each time reading reaches the end of the last one in order. A far skip asks for
// nothing: its page is read when touched. So a node whose memory is smaller than its index reads
// what searches use, in large requests, and nothing else.
#ifndef VFTS_ENGINE_POSTINGS_H
#define VFTS_ENGINE_POSTINGS_H

#include "segment.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace vfts {

constexpr std::uint32_t NO_DOC = 0xFFFFFFFFu;
constexpr std::size_t PREFETCH_WINDOW = 256 * 1024;
constexpr std::size_t PREFETCH_MIN = 32 * 1024;     // shorter lists: no prefetch
constexpr std::size_t MAX_BLOCK_BYTES = 2 + 2 * BLOCK * 4;    // doc_bits, tf_bits, 128 x 32 bits twice

// Asks the kernel to read [p, p + n) of a mapping ahead, asynchronously (no effect on pages that are
// in memory, nor on memory that is not a file mapping).
inline void prefetch_range(const void *p, std::size_t n)
{
    if (!n) return;
    static const std::uintptr_t page = static_cast<std::uintptr_t>(::sysconf(_SC_PAGESIZE));
    const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(p) & ~(page - 1);
    const std::uintptr_t e = reinterpret_cast<std::uintptr_t>(p) + n;
    ::madvise(reinterpret_cast<void *>(a), e - a, MADV_WILLNEED);
}

class PostingIter {
public:
    PostingIter() = default;
    PostingIter(const Segment &seg, std::uint32_t term) { init(seg, seg.info(term)); }
    // A list given by its TermInfo (also the postings of a stem group, which have no positions).
    PostingIter(const Segment &seg, const TermInfo &ti) { init(seg, ti); }

    void init(const Segment &seg, const TermInfo &ti)
    {
        df_ = ti.df;
        n_blocks_ = ti.n_blocks;
        pos_base_ = ti.pos_off == NO_POSITIONS ? nullptr : seg.positions() + ti.pos_off;
        max_tf_ = ti.max_tf;
        min_len_ = ti.min_len;
        if (df_ == 1) {
            single_ = true;
            docs_[0] = static_cast<std::uint32_t>(ti.post_off);
            tfs_[0] = ti.max_tf;
            block_n_ = 1;
            meta_ = nullptr;
            single_imp_ = Impacts{};
            single_imp_.n = 1;
            single_imp_.tf[0] = ti.max_tf;
            single_imp_.norm[0] = seg.norm(docs_[0]);
            term_imp_ = &single_imp_;
        } else {
            single_ = false;
            term_imp_ = reinterpret_cast<const Impacts *>(seg.postings() + ti.post_off);
            meta_ = reinterpret_cast<const BlockMeta *>(seg.postings() + ti.post_off + sizeof(Impacts));
            l1_ = reinterpret_cast<const L1Meta *>(seg.postings() + ti.post_off + sizeof(Impacts) + n_blocks_ * sizeof(BlockMeta));
            data_ = reinterpret_cast<const std::uint8_t *>(l1_ + l1_count(n_blocks_));
            block_n_ = 0;
            // a list of a few pages is read by its first miss: no system call for it (a pattern
            // can open many thousands of short lists)
            const auto *head = reinterpret_cast<const std::uint8_t *>(term_imp_);
            data_len_ = meta_[n_blocks_ - 1].data_off + MAX_BLOCK_BYTES;    // at most: the last block's size is in its data
            if (static_cast<std::size_t>(data_ - head) + data_len_ > PREFETCH_MIN) {
                prefetch_range(head, std::min<std::size_t>(data_ - head, PREFETCH_WINDOW));
                pf_end_ = std::min(data_len_, PREFETCH_WINDOW);
                prefetch_range(data_, pf_end_);
            } else {
                pf_end_ = data_len_;
            }
        }
        block_ = 0;
        tfs_stale_ = false;
        decoded_ = single_ ? 0 : NO_DOC;
        i_ = 0;
        doc_ = NO_DOC;
        positioned_ = false;
        pos_ptr_ = pos_base_;
        pos_block_ = NO_DOC;
        pos_i_ = 0;
    }

    std::uint32_t df() const { return df_; }
    // Norms to prefetch when a block is decoded (the scorer reads norms[doc] of its documents).
    void prefetch_norms(const std::uint8_t *norms) { norms_ = norms; }
    std::uint32_t doc() const { return doc_; }
    std::uint32_t tf() const { if (tfs_stale_) fill_tfs(); return tfs_[i_]; }
    std::uint32_t term_max_tf() const { return max_tf_; }
    std::uint32_t term_min_len() const { return min_len_; }

    // Counting: sets bit (d - w0) of bits for every document d in [doc(), w1) and leaves the
    // iterator at its first document >= w1 (or NO_DOC). Positioned at a document >= w0 first (the
    // caller's advance). Whole blocks at a time, docnos only: a block's tfs are decoded later only
    // if something asks for them (Lucene's BooleanScorer counts a disjunction the same way).
    void or_into(std::uint64_t *bits, std::uint32_t w0, std::uint32_t w1)
    {
        if (!positioned_) advance(w0);
        if (doc_ == NO_DOC || doc_ >= w1) return;
        if (single_) {
            bits[(doc_ - w0) >> 6] |= 1ull << ((doc_ - w0) & 63);
            doc_ = NO_DOC;
            return;
        }
        for (;;) {
            std::uint32_t i = i_;
            const std::uint32_t n = block_n_;
            while (i < n && docs_[i] < w1) {
                const std::uint32_t r = docs_[i] - w0;
                bits[r >> 6] |= 1ull << (r & 63);
                ++i;
            }
            if (i < n) { i_ = i; doc_ = docs_[i]; return; }
            if (block_ + 1 >= n_blocks_) { i_ = n - 1; doc_ = NO_DOC; return; }
            ++block_;
            decode(block_, false, true);
            i_ = 0;
        }
    }

    // Moves to the next document; returns it (NO_DOC at the end).
    std::uint32_t next()
    {
        if (!positioned_) return advance(0);
        if (doc_ == NO_DOC) return NO_DOC;
        if (i_ + 1 < block_n_) { ++i_; return doc_ = docs_[i_]; }
        if (single_ || block_ + 1 >= n_blocks_) return doc_ = NO_DOC;
        ++block_;
        decode(block_);
        i_ = 0;
        return doc_ = docs_[0];
    }

    // Moves to the first document >= target (never backwards); returns it or NO_DOC.
    std::uint32_t advance(std::uint32_t target)
    {
        if (positioned_ && (doc_ == NO_DOC || doc_ >= target)) return doc_;
        const bool first = !positioned_;
        positioned_ = true;
        if (single_) return doc_ = (first && docs_[0] >= target) ? docs_[0] : NO_DOC;
        if (meta_[block_].last_doc < target) {
            // skip whole blocks by their last docno
            std::uint32_t b = block_ + 1;
            if (l1_ && n_blocks_ - b > L1_BLOCKS) {
                // whole groups of L1_BLOCKS blocks first, by the group's last docno
                std::uint32_t g = b / L1_BLOCKS;
                const std::uint32_t ng = l1_count(n_blocks_);
                while (g + 1 < ng && l1_[g].last_doc < target) ++g;
                b = std::max(b, g * L1_BLOCKS);
            }
            while (b < n_blocks_ && meta_[b].last_doc < target) ++b;
            if (b >= n_blocks_) { block_ = n_blocks_ - 1; return doc_ = NO_DOC; }
            block_ = b;
            i_ = 0;
        }
        if (decoded_ != block_) { decode(block_); i_ = 0; }
        // the block's last doc is >= target: a few steps first (the next document is the usual
        // target), then a binary search for a far one
        for (int k = 0; k < 8 && docs_[i_] < target; ++k) ++i_;
        if (docs_[i_] < target) i_ = static_cast<std::uint32_t>(std::lower_bound(docs_ + i_ + 1, docs_ + block_n_, target) - docs_);
        return doc_ = docs_[i_];
    }

    // The impacts of all the term's documents.
    const Impacts &term_impacts() const { return *term_imp_; }

    // Block-max support: the block that would hold `target`, without decoding it: its last docno
    // and its impacts. Returns false when target is past the last document.
    bool shallow(std::uint32_t target, std::uint32_t &last_doc, const Impacts *&imp) const
    {
        if (single_) {
            if (docs_[0] < target) return false;
            last_doc = docs_[0];
            imp = term_imp_;
            return true;
        }
        std::uint32_t b = block_;
        while (b < n_blocks_ && meta_[b].last_doc < target) ++b;
        if (b >= n_blocks_) return false;
        last_doc = meta_[b].last_doc;
        imp = &meta_[b].imp;
        return true;
    }

    // Calls f(impacts) for impacts that together cover every document in [t, upto] (and maybe more):
    // single blocks near the edges, groups of L1_BLOCKS blocks where a whole group starts inside.
    // Without decoding. Returns false (having stopped) after max_calls calls.
    template <class F> bool cover(std::uint32_t t, std::uint32_t upto, int max_calls, F f) const
    {
        if (single_) {
            if (docs_[0] >= t && docs_[0] <= upto) f(*term_imp_);
            return true;
        }
        std::uint32_t b = block_;
        if (b < n_blocks_ && meta_[b].last_doc < t) {
            std::uint32_t g = b / L1_BLOCKS;
            while (g + 1 < l1_count(n_blocks_) && l1_[g].last_doc < t) ++g;
            b = std::max(b, g * L1_BLOCKS);
            while (b < n_blocks_ && meta_[b].last_doc < t) ++b;
        }
        if (b >= n_blocks_) return true;
        if (meta_[b].last_doc >= upto) { f(meta_[b].imp); return true; }
        if (b + 1 < n_blocks_ && meta_[b + 1].last_doc >= upto) { f(meta_[b].imp); f(meta_[b + 1].imp); return true; }
        int calls = 0;
        for (std::uint32_t g = b / L1_BLOCKS; g < l1_count(n_blocks_); ++g) {     // groups: a superset of the range
            if (++calls > max_calls) return false;
            f(l1_[g].imp);
            if (l1_[g].last_doc >= upto) break;
        }
        return true;
    }

    // Calls f(impacts) for every block that overlaps [t, upto], without decoding. Returns false
    // (having stopped) when that is more than max_blocks blocks.
    template <class F> bool blocks_upto(std::uint32_t t, std::uint32_t upto, int max_blocks, F f) const
    {
        if (single_) {
            if (docs_[0] >= t && docs_[0] <= upto) f(*term_imp_);
            return true;
        }
        std::uint32_t b = block_;
        while (b < n_blocks_ && meta_[b].last_doc < t) ++b;
        for (int k = 0; b < n_blocks_; ++b) {
            if (++k > max_blocks) return false;
            f(meta_[b].imp);
            if (meta_[b].last_doc >= upto) break;
        }
        return true;
    }

    // The positions of the current document, appended to out (ascending).
    void positions(std::vector<std::uint32_t> &out)
    {
        if (pos_block_ != (single_ ? 0 : block_) || pos_i_ > i_) {
            pos_block_ = single_ ? 0 : block_;
            pos_ptr_ = pos_base_ + (single_ ? 0 : meta_[block_].pos_off);
            pos_i_ = 0;
        }
        if (tfs_stale_) fill_tfs();
        while (pos_i_ < i_) { skip_varints(pos_ptr_, tfs_[pos_i_]); ++pos_i_; }
        const std::uint32_t n = tfs_[i_];
        std::uint32_t p = 0;
        for (std::uint32_t k = 0; k < n; ++k) { p += get_varint(pos_ptr_); out.push_back(p); }
        ++pos_i_;
    }

private:
    // prefetch: also the norms of the block's documents (a list that is read document by document;
    // a list that is only probed at a few documents does not need them)
    // docs_only: the tfs of the block are decoded by fill_tfs when first asked for
    void decode(std::uint32_t b, bool prefetch = true, bool docs_only = false)
    {
        const BlockMeta &m = meta_[b];
        const std::uint32_t n = b + 1 < n_blocks_ ? BLOCK : df_ - b * BLOCK;
        const std::uint8_t *p = data_ + m.data_off;
        if (m.data_off + MAX_BLOCK_BYTES > pf_end_ && pf_end_ < data_len_) {
            // reading in order reached the end of what was asked for: ask for the next window;
            // a far skip asks for nothing (only the pages it touches are read)
            const bool in_order = (decoded_ != NO_DOC && b == decoded_ + 1) || m.data_off <= pf_end_ + PREFETCH_WINDOW / 4;
            if (in_order) {
                const std::size_t from = std::max<std::size_t>(pf_end_, m.data_off);
                const std::size_t to = std::min(data_len_, from + PREFETCH_WINDOW);
                prefetch_range(data_ + from, to - from);
                pf_end_ = to;
            }
        }
        const std::uint32_t db = p[0];
        unpack_bits(p + 2, n, db, docs_);
        std::uint32_t prev = b == 0 ? NO_DOC : meta_[b - 1].last_doc;     // NO_DOC + 1 wraps to 0
        for (std::uint32_t k = 0; k < n; ++k) { prev += docs_[k] + 1; docs_[k] = prev; }
        block_n_ = n;
        decoded_ = b;
        tfs_stale_ = true;
        if (!docs_only) fill_tfs();
        if (norms_ && prefetch) for (std::uint32_t k = 0; k < n; k += 1) __builtin_prefetch(norms_ + docs_[k]);
    }
    void fill_tfs() const
    {
        const std::uint8_t *p = data_ + meta_[decoded_].data_off;
        unpack_bits(p + 2 + packed_bytes(block_n_, p[0]), block_n_, p[1], tfs_);
        for (std::uint32_t k = 0; k < block_n_; ++k) tfs_[k] += 1;
        tfs_stale_ = false;
    }

    std::uint32_t df_ = 0, n_blocks_ = 0, max_tf_ = 0, min_len_ = 0;
    bool single_ = false, positioned_ = false;
    const BlockMeta *meta_ = nullptr;
    const L1Meta *l1_ = nullptr;
    const Impacts *term_imp_ = nullptr;
    const std::uint8_t *norms_ = nullptr;
    Impacts single_imp_{};
    const std::uint8_t *data_ = nullptr;
    std::size_t data_len_ = 0, pf_end_ = 0;     // the block data's length (at most), what was prefetched
    const std::uint8_t *pos_base_ = nullptr;
    std::uint32_t block_ = 0, decoded_ = NO_DOC, block_n_ = 0, i_ = 0, doc_ = NO_DOC;
    std::uint32_t docs_[BLOCK];
    mutable std::uint32_t tfs_[BLOCK];
    mutable bool tfs_stale_ = false;      // the decoded block's tfs are not decoded yet (or_into)
    const std::uint8_t *pos_ptr_ = nullptr;
    std::uint32_t pos_block_ = NO_DOC, pos_i_ = 0;
};

// All docnos of a term, ascending.
inline void term_docs(const Segment &seg, std::uint32_t term, std::vector<std::uint32_t> &out)
{
    PostingIter it(seg, term);
    for (std::uint32_t d = it.next(); d != NO_DOC; d = it.next()) out.push_back(d);
}

} // namespace vfts

#endif
