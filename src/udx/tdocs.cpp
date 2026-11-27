// vfts.tdocs(doc_id, body USING PARAMETERS index, version [, cache_dir] [, remove]) OVER(PARTITION NODES)
//
// Writes the document store of an index on this node (src/engine/docstore.h) from the rows it
// gets: every (doc_id, text) of the source table, as vfts.refresh_docs sends them. Rows with a
// NULL doc_id are skipped; a NULL text is stored as empty. remove=true: removes the store instead.
// Output: one row per node: (node_name, status 'loaded' or 'removed', rows, bytes).
#include "udx_common.h"
#include "../engine/docstore.h"

#include <sys/stat.h>

using namespace Vertica;
using namespace vfts_udx;

namespace {

class TDocs : public TransformFunction {
public:
    void processPartition(ServerInterface &srv, PartitionReader &in, PartitionWriter &out) override
    {
        try {
            run(srv, in, out);
        } catch (const std::exception &e) {
            vt_report_error(0, "tdocs on %s: %s", srv.getCurrentNodeName().c_str(), e.what());
        }
    }

private:
    void run(ServerInterface &srv, PartitionReader &in, PartitionWriter &out)
    {
        Settings s(srv);
        const std::string index = read_index_name(s);
        const std::string cache_dir = resolve_cache_dir(s);
        std::uint64_t rows = 0, bytes = 0;
        const bool remove = s.boolean("remove", false);
        if (remove) {
            vfts::remove_docstore(cache_dir, index);
        } else {
            const std::int64_t version = s.integer("version", 0);
            if (version < 1) fail("parameter version must be at least 1");
            const std::string dir = cache_dir + "/" + index;
            struct stat st{};
            if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
                fail("no cache of index " + index + " on this node: run CALL vfts.load_all('" + index + "') first");
            vfts::DocStoreWriter w;
            do {
                if (in.isNull(0)) continue;
                if (++rows % 1000000 == 0 && isCanceled()) fail("canceled");
                if (in.isNull(1)) { w.add(in.getIntRef(0), std::string_view()); continue; }
                const VString &v = in.getStringRef(1);
                w.add(in.getIntRef(0), std::string_view(v.data(), v.length()));
                bytes += v.length();
            } while (in.next());
            w.write(dir, version);
        }
        out.getStringRef(0).copy(srv.getCurrentNodeName());
        out.getStringRef(1).copy(remove ? "removed" : "loaded");
        out.setInt(2, static_cast<vint>(rows));
        out.setInt(3, static_cast<vint>(bytes));
        out.next();
    }
};

class TDocsFactory : public TransformFunctionFactory {
public:
    void getPrototype(ServerInterface &, ColumnTypes &a, ColumnTypes &r) override
    {
        a.addInt();
        a.addLongVarchar();
        r.addVarchar();
        r.addVarchar();
        r.addInt();
        r.addInt();
    }
    void getReturnType(ServerInterface &, const SizedColumnTypes &, SizedColumnTypes &out) override
    {
        out.addVarchar(128, "node_name");
        out.addVarchar(16, "status");
        out.addInt("rows");
        out.addInt("bytes");
    }
    void getParameterType(ServerInterface &, SizedColumnTypes &p) override
    {
        p.addVarchar(128, "index");
        p.addInt("version");
        p.addBool("remove");
        p.addVarchar(1024, "cache_dir");
    }
    TransformFunction *createTransformFunction(ServerInterface &srv) override { return vt_createFuncObject<TDocs>(srv.allocator); }
};

} // namespace

RegisterFactory(TDocsFactory);
