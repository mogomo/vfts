#!/usr/bin/env bash
# A split index (0.7.0, parameter split_nodes, vfts_broker --split): every node of the subcluster
# searches only the segments it owns, the statistics stay the whole index's. The merged answers of
# the nodes must equal the unsplit index's, bit for bit: top k (ids and scores) and every match, the
# counts added up, on the snap and the live view, with deleted documents, an updated document and
# a live tail. Then the refusals, and the broker: a split broker answers as a plain one.
# Needs a database or subcluster of 2 nodes or more (skipped on one node); the broker part needs
# build/tools/vfts_broker (make tools) and curl.
set -uo pipefail
cd "$(dirname "$0")"; source ./lib.sh
echo "$TEST_NAME"

NODES=$(q "SELECT COUNT(*) FROM (SELECT vfts.tnode(k) OVER(PARTITION NODES) FROM vfts.probe) n")
if [ "${NODES:-0}" -lt 2 ] 2> /dev/null; then
    echo "  skipped: a split index needs 2 nodes or more (this database or subcluster has ${NODES:-?})"
    echo "$TEST_NAME: OK (skipped)"; exit 0
fi
NODELIST=$(q "SELECT node_name FROM (SELECT vfts.tnode(k) OVER(PARTITION NODES) FROM vfts.probe) n ORDER BY 1" | paste -sd, -)
echo "  nodes: $NODELIST"

q "CALL vfts.drop_index('vf_sp')" > /dev/null 2>&1
q "DROP SCHEMA IF EXISTS vf_sp CASCADE" > /dev/null
# 3,072 rows from vfts.probe (1,024 keys), a few words each; the index gets five segments of
# different sizes (create_index, then four loads with a refresh each; merge_factor keeps them)
q "CREATE SCHEMA vf_sp;
   CREATE TABLE vf_sp.src (doc_id INT NOT NULL, body LONG VARCHAR);
   INSERT INTO vf_sp.src SELECT d, CASE MOD(d, 5) WHEN 0 THEN 'contract indemnity clause' WHEN 1 THEN 'holmes watson baker street'
                                    WHEN 2 THEN 'indemnify the buyer under this contract' WHEN 3 THEN 'watson writes to holmes'
                                    ELSE 'a clause of the contract' END
                                 || CASE MOD(d, 3) WHEN 0 THEN ' renewal' WHEN 1 THEN ' baker' ELSE '' END || ' doc' || d::VARCHAR
       FROM (SELECT a.k + 1024 * b.j AS d FROM vfts.probe a CROSS JOIN (SELECT 0 AS j UNION ALL SELECT 1 UNION ALL SELECT 2) b) x;
   CREATE TABLE vf_sp.docs (doc_id INT NOT NULL, body LONG VARCHAR);
   INSERT INTO vf_sp.docs SELECT * FROM vf_sp.src WHERE doc_id <= 1200;
   COMMIT;" > /dev/null
q "CALL vfts.create_index('vf_sp', 'vf_sp.docs', 'refresh_every=0 merge_factor=50')" > /dev/null
for range in "1200 1800" "1800 2200" "2200 2500" "2500 2700"; do
    set -- $range
    q "INSERT INTO vf_sp.docs SELECT * FROM vf_sp.src WHERE doc_id > $1 AND doc_id <= $2; COMMIT;" > /dev/null
    q "CALL vfts.refresh_index('vf_sp')" > /dev/null
done
# deleted documents (tombstones after the refresh), then a live tail: new rows and an update
q "DELETE FROM vf_sp.docs WHERE MOD(doc_id, 13) = 0; COMMIT;" > /dev/null
q "CALL vfts.refresh_index('vf_sp')" > /dev/null
q "INSERT INTO vf_sp.docs SELECT * FROM vf_sp.src WHERE doc_id > 2700 AND doc_id <= 2760;
   UPDATE vf_sp.docs SET body = 'holmes renewal of the indemnity contract' WHERE doc_id IN (10, 20, 1210, 2210); COMMIT;" > /dev/null
SEGS=$(q "SELECT s.n_segments FROM vfts.index_stats s JOIN vfts.indexes i USING (index_id) WHERE i.index_name = 'vf_sp' ORDER BY s.gen DESC LIMIT 1")
expect "segments: more than the nodes" "$([ "${SEGS:-0}" -gt "$NODES" ] && echo yes)" "yes"

# the view's rows on every node: a broadcast join with the one row per node of vfts.tnode
bc() { echo "(SELECT /*+SYNTACTIC_JOIN*/ s.* FROM vf_sp.vf_sp_$1 s CROSS JOIN /*+DISTRIB(B,L)*/ (SELECT vfts.tnode(k) OVER(PARTITION NODES) FROM vfts.probe) p) r"; }
one() {   # view fn query k -> the unsplit answer
    case $2 in
        tsearch) q "SELECT doc_id || ' ' || score FROM (SELECT vfts.tsearch(* USING PARAMETERS index='vf_sp', query='$3', k=$4) OVER() FROM vf_sp.vf_sp_$1) r ORDER BY score DESC, doc_id" ;;
        tcount) q "SELECT SUM(count) FROM (SELECT vfts.tcount(* USING PARAMETERS index='vf_sp', query='$3') OVER() FROM vf_sp.vf_sp_$1) r" ;;
        tmatch) q "SELECT doc_id FROM (SELECT vfts.tmatch(* USING PARAMETERS index='vf_sp', query='$3') OVER() FROM vf_sp.vf_sp_$1) r ORDER BY 1" ;;
    esac
}
split() {   # view fn query k -> the merged answer of the nodes
    case $2 in
        tsearch) q "SELECT doc_id || ' ' || score FROM (SELECT vfts.tsearch(r.* USING PARAMETERS index='vf_sp', query='$3', k=$4, split_nodes='$NODELIST') OVER(PARTITION NODES) FROM $(bc "$1")) x ORDER BY score DESC, doc_id LIMIT $4" ;;
        tcount) q "SELECT SUM(count) FROM (SELECT vfts.tcount(r.* USING PARAMETERS index='vf_sp', query='$3', split_nodes='$NODELIST') OVER(PARTITION NODES) FROM $(bc "$1")) x" ;;
        tmatch) q "SELECT doc_id FROM (SELECT vfts.tmatch(r.* USING PARAMETERS index='vf_sp', query='$3', split_nodes='$NODELIST') OVER(PARTITION NODES) FROM $(bc "$1")) x ORDER BY 1" ;;
    esac
}
QUERIES=('contract' 'holmes OR indemnity' '"baker street"' 'contract w/3 clause' 'indemn*' 'watsn~1' 'holmes AND NOT watson' 'doc27*' 'renewal')
for view in snap live; do
    for qq in "${QUERIES[@]}"; do
        for k in 3 1000000; do
            expect "$view tsearch k=$k: $qq" "$(split $view tsearch "$qq" $k)" "$(one $view tsearch "$qq" $k)"
        done
        expect "$view tcount: $qq" "$(split $view tcount "$qq")" "$(one $view tcount "$qq")"
        expect "$view tmatch: $qq" "$(split $view tmatch "$qq")" "$(one $view tmatch "$qq")"
    done
done
# the work is shared: more than one node counts matches of its own
expect "more than one node searches" "$(q "SELECT COUNT(*) > 1 FROM (SELECT vfts.tcount(r.* USING PARAMETERS index='vf_sp', query='contract OR holmes', split_nodes='$NODELIST') OVER(PARTITION NODES) FROM $(bc snap)) x WHERE count > 0")" "t"
# the tail is searched by one node only: a new row is found once
expect "a live-tail row is found once" "$(q "SELECT COUNT(*) FROM (SELECT vfts.tmatch(r.* USING PARAMETERS index='vf_sp', query='doc2755', split_nodes='$NODELIST') OVER(PARTITION NODES) FROM $(bc live)) x")" "1"

expect_error "split_nodes without this node" \
    "SELECT COUNT(*) FROM (SELECT vfts.tsearch(r.* USING PARAMETERS index='vf_sp', query='contract', split_nodes='v_no_such_node') OVER(PARTITION NODES) FROM $(bc snap)) x" \
    "not among the nodes"
expect_error "tserve: a tcp endpoint needs split_nodes" \
    "SELECT vfts.tserve(* USING PARAMETERS index='vf_sp', endpoint='tcp:127.0.0.1:19999', token='0123456789abcdef0123') OVER() FROM vf_sp.vf_sp_snap" \
    "a tcp: endpoint is for a split index only"
expect_error "tserve: a tcp port below 1024" \
    "SELECT vfts.tserve(r.* USING PARAMETERS index='vf_sp', endpoint='tcp:127.0.0.1:80', token='0123456789abcdef0123', split_nodes='$NODELIST') OVER(PARTITION NODES) FROM $(bc snap)" \
    "the port must be 1024 to 65535"

# the broker: --split answers as a plain broker (one tserve on this node with every segment)
BROKER=../../build/tools/vfts_broker
if [ -x "$BROKER" ] && command -v curl > /dev/null; then
    ADDR=$(q "SELECT node_address FROM v_catalog.nodes WHERE node_name = (SELECT node_name FROM v_monitor.current_session)")
    for view in snap live; do
        pp=$((19400 + RANDOM % 400)); sp=$((pp + 1)); tp=$((pp + 500))
        "$BROKER" --port "$pp" --schema vf_sp --view "$view" --mode serve > /tmp/vf_sp_plain.$$.log 2>&1 &
        b1=$!
        "$BROKER" --port "$sp" --schema vf_sp --view "$view" --mode serve --split "$ADDR:$tp" > /tmp/vf_sp_split.$$.log 2>&1 &
        b2=$!
        sleep 1
        post() { curl -s -m 120 -XPOST "localhost:$1/vf_sp/$2" -d "$3" | sed -E 's/"took": [0-9.]+, //; s/"batch": [0-9]+, //'; }
        for qq in "${QUERIES[@]}"; do
            body=$(python3 -c 'import json, sys; print(json.dumps({"query": sys.argv[1], "k": 5}))' "$qq")
            a=$(post "$pp" _search "$body"); b=$(post "$sp" _search "$body")
            expect "broker $view _search: $qq" "$b" "$a"
            expect "broker $view _count: $qq" "$(post "$sp" _count "$body")" "$(post "$pp" _count "$body")"
        done
        expect "broker $view: fetch refused" "$(post "$sp" _search '{"query": "contract", "fetch": true}' | grep -c 'not served for a split index')" "1"
        expect "broker $view: works after a refusal" "$(post "$sp" _count '{"query": "contract"}')" "$(post "$pp" _count '{"query": "contract"}')"
        kill $b1 $b2 2> /dev/null; wait $b1 $b2 2> /dev/null
    done
    rm -f /tmp/vf_sp_plain.$$.log /tmp/vf_sp_split.$$.log
else
    echo "  skipped: the broker part ($BROKER and curl)"
fi

q "CALL vfts.drop_index('vf_sp')" > /dev/null
q "DROP SCHEMA IF EXISTS vf_sp CASCADE" > /dev/null
done_test
