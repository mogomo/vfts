#!/usr/bin/env bash
# The document store (vfts 0.6.0) through tools/vfts_broker: _mget returns the table's text of
# each id (serve: from the store; sql: from the table), unknown ids are left out, a search with
# fetch returns tsearch's hits with their text, texts with quotes, tabs, newlines, backslashes
# and non-ASCII survive, _doc writes rows (group commit) that the live view finds at once,
# refresh_docs is refused for an index with an access policy, and drop_docs removes the store.
# The same for --docs input (tserve reads the table's documents, no store needed).
# Needs build/tools/vfts_broker (make tools), curl and python3.
set -uo pipefail
cd "$(dirname "$0")"; source ./lib.sh
echo "$TEST_NAME"
BROKER=../../build/tools/vfts_broker
[ -x "$BROKER" ] || { echo "  FAIL $BROKER missing (make tools)"; exit 1; }

q "CALL vfts.drop_index('vf_dc')" > /dev/null 2>&1
q "DROP SCHEMA IF EXISTS vf_dc CASCADE" > /dev/null
q "CREATE SCHEMA vf_dc;
   CREATE TABLE vf_dc.docs (doc_id INT NOT NULL, body LONG VARCHAR);
   INSERT INTO vf_dc.docs SELECT k, 'alpha ' || CASE WHEN MOD(k, 3) = 0 THEN 'bravo charlie ' ELSE 'delta ' END || 'doc' || k::VARCHAR FROM vfts.probe;
   INSERT INTO vf_dc.docs VALUES (900001, E'quote \" tab \t newline \n backslash \\\\ pipe | הספק alpha');
   INSERT INTO vf_dc.docs VALUES (900002, '');
   COMMIT;" > /dev/null
q "CALL vfts.create_index('vf_dc', 'vf_dc.docs')" > /dev/null

q "CALL vfts.refresh_docs('vf_dc')" > /dev/null 2>&1
expect "refresh_docs" "$?" "0"

post() { curl -s -m 30 -XPOST "localhost:$1/vf_dc/$2" -d "$3"; }
ids() { python3 -c 'import json,sys; d=json.load(sys.stdin); [print(x["id"], json.dumps(x["body"], ensure_ascii=False)) for x in d["docs"]]'; }
tbl() { q "SELECT doc_id FROM vf_dc.docs WHERE doc_id IN ($1) ORDER BY doc_id" | while read -r i; do
          python3 -c 'import json,sys; print(sys.argv[1], json.dumps(sys.stdin.read()[:-1], ensure_ascii=False))' "$i" < <(vsql -X -A -t -c "SELECT body FROM vf_dc.docs WHERE doc_id = $i"); done; }
hitsf() { python3 -c 'import json,sys; d=json.load(sys.stdin); [print(h["id"], "%.4f" % h["score"], len(h["body"])) for h in sorted(d["hits"], key=lambda h: (-h["score"], h["id"]))]'; }
tsf() { q "SELECT r.doc_id || ' ' || ROUND(r.score, 4) || ' ' || OCTET_LENGTH(d.body) FROM (SELECT vfts.tsearch(* USING PARAMETERS index='vf_dc', query='$1', k=5) OVER() FROM vf_dc.vf_dc_snap) r JOIN vf_dc.docs d USING (doc_id) ORDER BY r.score DESC, r.doc_id" |
        awk '{printf "%s %.4f %s\n", $1, $2, $3}'; }
for mode in serve sql input; do
    port=$((19900 + RANDOM % 90))
    if [ "$mode" = input ]; then opts="--mode serve --docs input"; else opts="--mode $mode"; fi
    # shellcheck disable=SC2086
    "$BROKER" --port "$port" --schema vf_dc $opts --k 5 > /tmp/vf_dc_broker.$$.log 2>&1 &
    bp=$!
    sleep 1
    expect "$mode: _mget" "$(post "$port" _mget '{"ids": [3, 7, 900001, 900002]}' | ids | sort -n)" "$(tbl '3, 7, 900001, 900002')"
    expect "$mode: _mget, unknown ids left out" "$(post "$port" _mget '{"ids": [5, 123456789]}' | ids | cut -d' ' -f1)" "5"
    # bodies are compared by their length in bytes (the special characters are checked by _mget)
    expect "$mode: search with fetch" "$(post "$port" _search '{"query": "bravo", "fetch": true}' | hitsf | python3 -c '
import sys
for l in sys.stdin: i, s, n = l.split(); print(i, s, n)')" "$(tsf bravo | python3 -c '
import sys
for l in sys.stdin: i, s, n = l.split(); print(i, s, n)')"
    kill "$bp" 2> /dev/null; wait "$bp" 2> /dev/null
done

# writes: group commit through the broker, found at once through the live view
port=$((19990 + RANDOM % 9))
"$BROKER" --port "$port" --schema vf_dc --mode sql --view live --sessions 2 > /tmp/vf_dc_broker.$$.log 2>&1 &
bp=$!
sleep 1
for i in $(seq 1 20); do post "$port" _doc "{\"id\": $((800000 + i)), \"body\": \"zulu yankee $i\"}" > /tmp/vf_dc_w.$$.$i & done
wait $(jobs -p | grep -v "^$bp$") 2> /dev/null
expect "_doc: 20 acknowledged" "$(cat /tmp/vf_dc_w.$$.* | grep -o '"created"' | wc -l | tr -d ' ')" "20"
expect "_doc: rows in the table" "$(q "SELECT COUNT(*) FROM vf_dc.docs WHERE doc_id > 800000 AND doc_id < 900000")" "20"
expect "_doc: found through the live view" "$(post "$port" _search '{"query": "yankee", "k": 50}' | python3 -c 'import json,sys; print(len(json.load(sys.stdin)["hits"]))')" "20"
expect "_doc: a bad body" "$(post "$port" _doc '{"body": "no id"}' | grep -c error)" "1"
kill "$bp" 2> /dev/null; wait "$bp" 2> /dev/null
rm -f /tmp/vf_dc_w.$$.* /tmp/vf_dc_broker.$$.log

# drop_docs: get is refused afterwards
q "CALL vfts.drop_docs('vf_dc')" > /dev/null
port=$((19800 + RANDOM % 90))
"$BROKER" --port "$port" --schema vf_dc --mode serve > /dev/null 2>&1 &
bp=$!
sleep 1
expect "drop_docs: no store" "$(post "$port" _mget '{"ids": [3]}' | grep -c 'no document store')" "1"
kill "$bp" 2> /dev/null; wait "$bp" 2> /dev/null

# an index with a row access policy: refused
q "CREATE ACCESS POLICY ON vf_dc.docs FOR ROWS WHERE doc_id > 0 ENABLE" > /dev/null
q "CALL vfts.check_access('vf_dc')" > /dev/null
expect "access policy: refused" "$(q "CALL vfts.refresh_docs('vf_dc')" 2>&1 | grep -c 'access policies')" "1"
q "DROP ACCESS POLICY ON vf_dc.docs FOR ROWS" > /dev/null

q "CALL vfts.drop_index('vf_dc')" > /dev/null
q "DROP SCHEMA vf_dc CASCADE" > /dev/null
done_test
