#!/usr/bin/env bash
# Writes through tools/vfts_broker (vfts 0.8.0): _bulk puts many documents into the table with one
# COPY; with --journal, _doc and _bulk are acknowledged once in the broker's journal (fsync), every
# acknowledged document reaches the table exactly once, a text longer than the column and a user
# without INSERT are refused before anything is acknowledged, a journal left behind is copied into
# the table when the broker starts (doc_ids already there left out, a cut-off last record ignored)
# and removed, and a second broker cannot use the same journal directory.
# Needs build/tools/vfts_broker (make tools), curl and python3.
set -uo pipefail
cd "$(dirname "$0")"; source ./lib.sh
echo "$TEST_NAME"
BROKER=../../build/tools/vfts_broker
[ -x "$BROKER" ] || { echo "  FAIL $BROKER missing (make tools)"; exit 1; }
J=/tmp/vf_wr_journal.$$
LOG=/tmp/vf_wr_broker.$$.log
rm -rf "$J"

q "CALL vfts.drop_index('vf_wr')" > /dev/null 2>&1
q "DROP SCHEMA IF EXISTS vf_wr CASCADE" > /dev/null
q "DROP USER IF EXISTS vf_wr_ro CASCADE" > /dev/null 2>&1
q "CREATE SCHEMA vf_wr;
   CREATE TABLE vf_wr.docs (doc_id INT NOT NULL, body VARCHAR(200));
   INSERT INTO vf_wr.docs SELECT k, 'alpha doc' || k::VARCHAR FROM vfts.probe;
   COMMIT;" > /dev/null
q "CALL vfts.create_index('vf_wr', 'vf_wr.docs')" > /dev/null
q "CREATE USER vf_wr_ro IDENTIFIED BY 'Pw_vf_wr_ro_9'; GRANT USAGE ON SCHEMA vf_wr TO vf_wr_ro; GRANT SELECT ON vf_wr.docs TO vf_wr_ro;" > /dev/null

post() { curl -s -m 30 -XPOST "localhost:$1/vf_wr/$2" -d "$3"; }
cnt() { q "SELECT COUNT(*) || ' ' || COUNT(DISTINCT doc_id) FROM vf_wr.docs WHERE doc_id BETWEEN $1 AND $2"; }
bulk() {    # bulk <first id> <n> <word>: {"docs": [...]}
    python3 -c 'import json,sys; a,n,w=int(sys.argv[1]),int(sys.argv[2]),sys.argv[3]; print(json.dumps({"docs":[{"id":a+i,"body":f"{w} bulk {i}"} for i in range(n)]}))' "$1" "$2" "$3"; }
field() { python3 -c 'import json,sys; d=json.load(sys.stdin); print(d.get(sys.argv[1]))' "$1"; }
start() {   # start <port> [options]: the broker, ready when it answers
    local port=$1; shift
    "$BROKER" --port "$port" --schema vf_wr --mode sql --view live --sessions 1 "$@" > "$LOG" 2>&1 &
    bp=$!
    for _ in $(seq 1 50); do curl -s -m 1 -XPOST "localhost:$port/vf_wr/_count" -d '{}' > /dev/null && return 0; sleep 0.2; done
    return 1
}

# _bulk without the journal: acknowledged after its COPY committed, found at once (live view)
port=$((19800 + RANDOM % 90))
start "$port"
expect "_bulk: 50 created" "$(post "$port" _bulk "$(bulk 600001 50 kilo)" | field count)" "50"
expect "_bulk: rows in the table" "$(cnt 600001 600050)" "50 50"
expect "_bulk: found through the live view" "$(post "$port" _count '{"query": "kilo"}' | field count)" "50"
expect "_bulk: no docs" "$(post "$port" _bulk '{"docs": []}' | grep -c 'empty')" "1"
expect "_bulk: a document without id" "$(post "$port" _bulk '{"docs": [{"body": "x"}]}' | grep -c 'needs')" "1"
expect "_bulk: not an array" "$(post "$port" _bulk '{"docs": 5}' | grep -c 'not an array')" "1"
expect "_bulk: other keys skipped" "$(post "$port" _bulk '{"docs": [{"id": 600099, "lang": "en", "n": 1.5, "x": null, "body": "lima \"q\" \\ | end"}]}' | field count)" "1"
expect "_bulk: special characters kept" "$(q "SELECT body FROM vf_wr.docs WHERE doc_id = 600099")" 'lima "q" \ | end'
kill "$bp" 2> /dev/null; wait "$bp" 2> /dev/null

# --journal: acknowledged after the fsync, every document in the table exactly once
port=$((19890 + RANDOM % 9))
start "$port" --journal "$J" --writers 2 || echo "  FAIL broker with --journal did not start: $(cat "$LOG")"
for i in $(seq 1 20); do post "$port" _doc "{\"id\": $((610000 + i)), \"body\": \"mike $i\"}" > /tmp/vf_wr_w.$$.$i & done
for b in 0 1 2; do post "$port" _bulk "$(bulk $((611000 + b * 100)) 100 mike)" > /tmp/vf_wr_b.$$.$b & done
wait $(jobs -p | grep -v "^$bp$") 2> /dev/null
expect "journal: _doc acknowledged" "$(cat /tmp/vf_wr_w.$$.* | grep -o '"journaled": true' | wc -l | tr -d ' ')" "20"
expect "journal: _bulk acknowledged" "$(cat /tmp/vf_wr_b.$$.* | grep -o '"journaled": true' | wc -l | tr -d ' ')" "3"
for _ in $(seq 1 50); do [ "$(cnt 610001 611299)" = "320 320" ] && break; sleep 0.2; done
expect "journal: all in the table, once" "$(cnt 610001 611299)" "320 320"
expect "journal: found through the live view" "$(post "$port" _count '{"query": "mike"}' | field count)" "320"
long=$(python3 -c 'print("x" * 250)')
expect "journal: longer than the column, refused" "$(post "$port" _doc "{\"id\": 612001, \"body\": \"$long\"}" | grep -c 'holds 200')" "1"
expect "journal: user without INSERT, refused" "$(curl -s -m 30 -u vf_wr_ro:Pw_vf_wr_ro_9 -XPOST "localhost:$port/vf_wr/_doc" -d '{"id": 612002, "body": "november"}' | grep -c 'no INSERT privilege')" "1"
expect "journal: nothing of them in the table" "$(cnt 612001 612002)" "0 0"
# a second broker on the same directory
"$BROKER" --port $((port + 100)) --schema vf_wr --journal "$J" > /tmp/vf_wr_b2.$$.log 2>&1
expect "journal: directory in use" "$?:$(grep -c 'in use' /tmp/vf_wr_b2.$$.log)" "1:1"
kill "$bp" 2> /dev/null; wait "$bp" 2> /dev/null
expect "journal: committed files removed (only the last remains)" "$(ls "$J" | grep -c '\.journal$')" "1"
expect "journal: the last file is empty once all is committed" "$(find "$J" -name '*.journal' -size +0c | wc -l | tr -d ' ')" "0"
# committed documents deleted afterwards do not come back when the broker starts again
q "DELETE FROM vf_wr.docs WHERE doc_id BETWEEN 610001 AND 611299; COMMIT;" > /dev/null
start "$port" --journal "$J" || echo "  FAIL broker did not start again: $(cat "$LOG")"
expect "journal: deleted documents stay deleted after a restart" "$(cnt 610001 611299)" "0 0"
kill "$bp" 2> /dev/null; wait "$bp" 2> /dev/null

# replay at the start: 10 documents in a journal, 5 of them already in the table, a cut-off record at the end
q "INSERT INTO vf_wr.docs SELECT 700000 + k, 'oscar ' || k::VARCHAR FROM vfts.probe WHERE k BETWEEN 1 AND 5; COMMIT;" > /dev/null
rm -f "$J"/*.journal
python3 - "$J/vf_wr._.1.journal" <<'EOF'
import struct, sys
def fnv(b, h=2166136261):
    for c in b: h = ((h ^ c) * 16777619) & 0xffffffff
    return h
with open(sys.argv[1], "wb") as f:
    for i in range(1, 11):
        body = f"oscar {i}".encode()
        f.write(struct.pack("<Iq", len(body), 700000 + i) + struct.pack("<I", fnv(body, fnv(struct.pack("<q", 700000 + i)))) + body)
    f.write(struct.pack("<Iq", 50, 700099) + b"cut")      # never acknowledged: ignored
EOF
port=$((19790 + RANDOM % 9))
start "$port" --journal "$J" || echo "  FAIL broker did not start: $(cat "$LOG")"
expect "replay: every document once" "$(cnt 700001 700010)" "10 10"
expect "replay: the cut-off record left out" "$(cnt 700099 700099)" "0 0"
expect "replay: reported" "$(grep -c '1 file(s), 10 document(s), 5 copied' "$LOG")" "1"
expect "replay: file removed" "$(ls "$J" | grep -c '^vf_wr\._\.1\.journal$')" "0"
kill "$bp" 2> /dev/null; wait "$bp" 2> /dev/null

rm -rf "$J" /tmp/vf_wr_w.$$.* /tmp/vf_wr_b.$$.* /tmp/vf_wr_b2.$$.log "$LOG"
q "CALL vfts.drop_index('vf_wr')" > /dev/null
q "DROP SCHEMA vf_wr CASCADE" > /dev/null
q "DROP USER vf_wr_ro CASCADE" > /dev/null 2>&1
done_test
