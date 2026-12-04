#!/usr/bin/env bash
# End-to-end test. Runs a Central Repository, two Normal Users and a Super User
# on one Linux machine, each on its own loopback address (DBIN_BIND_IP), and
# drives them through every command. Needs bash, python3 and the build tools.
#
#   bash tests/e2e.sh            (set KEEP_WORK=1 to keep the working folder)
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d)
CR_IP=127.0.0.10
NU1_IP=127.0.0.11
NU2_IP=127.0.0.12
SU_IP=127.0.0.13
OUTSIDER_IP=127.0.0.99
WRONG_TOKEN=00000000000000000000000000000000

failures=0
declare -A PID FD

pass() { echo "  ok: $1"; }
fail() { echo "  FAIL: $1"; failures=$((failures + 1)); }
check() { local desc=$1; shift; if "$@"; then pass "$desc"; else fail "$desc"; fi; }

cleanup() {
  for name in "${!PID[@]}"; do kill "${PID[$name]}" 2>/dev/null; done
  wait 2>/dev/null
  if [ "$failures" -gt 0 ]; then
    for log in "$WORK"/*/out.log; do echo "===== $log"; cat "$log"; done
  fi
  if [ "${KEEP_WORK:-0}" = 1 ]; then echo "Working folder kept: $WORK"; else rm -rf "$WORK"; fi
}
trap cleanup EXIT

for dir in Central_Repository Normal_User Super_User; do
  make -s -C "$ROOT/$dir" || exit 1
done

# start <name> <ip> <binary>: runs a program in $WORK/<name>, reading its
# commands from a FIFO that say() writes to.
start() {
  local name=$1 ip=$2 bin=$3 fd
  mkdir -p "$WORK/$name"
  [ -p "$WORK/$name/in" ] || mkfifo "$WORK/$name/in"
  (cd "$WORK/$name" && DBIN_BIND_IP=$ip exec "$bin" < in >> out.log 2>&1) &
  PID[$name]=$!
  exec {fd}> "$WORK/$name/in"
  FD[$name]=$fd
}

say() { echo "$2" >&"${FD[$1]}"; }

# wait_for <seconds> <command...>: retries the command until it succeeds.
wait_for() {
  local tries=$(( $1 * 5 )) i
  shift
  for ((i = 0; i < tries; i++)); do
    "$@" && return 0
    sleep 0.2
  done
  return 1
}

log_has() { grep -qF -- "$2" "$WORK/$1/out.log"; }
log_count() { grep -cF -- "$2" "$WORK/$1/out.log"; }
same() { cmp -s "$1" "$2"; }
missing() { [ ! -e "$1" ]; }
gone() {
  local state
  state=$(ps -o stat= -p "${PID[$1]}" 2>/dev/null)
  [ -z "$state" ] || [[ $state == Z* ]]
}
alive() { ! gone "$1"; }

# raw_request <source_ip> <dest_ip> <request line>: prints the first reply line.
raw_request() {
  python3 - "$@" <<'EOF'
import socket, sys
src, dst, line = sys.argv[1:4]
s = socket.socket()
s.bind((src, 0))
s.settimeout(5)
try:
    s.connect((dst, 9000))
    s.sendall(line.encode() + b"\n")
    print(s.makefile().readline().strip())
except OSError as e:
    print("error:", e)
EOF
}

# udp_send <source_ip> <dest_ip> <port> <message>
udp_send() {
  python3 - "$@" <<'EOF'
import socket, sys
src, dst, port, msg = sys.argv[1:5]
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind((src, 0))
s.sendto(msg.encode(), (dst, int(port)))
EOF
}

echo "== Startup (nodes first, Super User last)"
start cr $CR_IP "$ROOT/Central_Repository/cr"
start nu1 $NU1_IP "$ROOT/Normal_User/nu"
start nu2 $NU2_IP "$ROOT/Normal_User/nu"
start su $SU_IP "$ROOT/Super_User/su"
printf '2\n%s\n%s\n%s\n%s\n' $NU1_IP $NU2_IP $CR_IP $SU_IP >&"${FD[su]}"
check "every node joins" wait_for 15 log_has su "(3 of 3 nodes online)"

echo "hello from the super user" > "$WORK/su/a.txt"
head -c 5000000 /dev/urandom > "$WORK/nu1/big.bin"
echo "quarterly numbers" > "$WORK/nu1/my report.txt"
echo "deposit me" > "$WORK/nu1/dep.txt"
cp "$WORK/nu1/dep.txt" "$WORK/dep.orig"

echo "== Peer transfers"
say su "fnu $NU1_IP a.txt"
check "SU -> NU (fnu) arrives intact" wait_for 10 same "$WORK/su/a.txt" "$WORK/nu1/nu_recv_from_su/a.txt"
say nu1 "fsu $SU_IP my report.txt"
check "NU -> SU (fsu) works with a space in the name" wait_for 10 same "$WORK/nu1/my report.txt" "$WORK/su/su_recv_from_nu/my report.txt"
say nu1 "fnu $NU2_IP big.bin"
check "NU -> NU (fnu) delivers a 5 MB file intact" wait_for 15 same "$WORK/nu1/big.bin" "$WORK/nu2/nu_recv_from_nu/big.bin"
say nu1 "fnu $NU2_IP big.bin"
check "a second copy is saved beside the first, not over it" wait_for 15 same "$WORK/nu1/big.bin" "$WORK/nu2/nu_recv_from_nu/big (1).bin"
say nu1 "fnu $NU2_IP big.bin"
say su "fnu $NU2_IP a.txt"
check "simultaneous transfers to one node both arrive (1/2)" wait_for 15 same "$WORK/nu1/big.bin" "$WORK/nu2/nu_recv_from_nu/big (2).bin"
check "simultaneous transfers to one node both arrive (2/2)" wait_for 15 same "$WORK/su/a.txt" "$WORK/nu2/nu_recv_from_su/a.txt"

echo "== Central Repository"
say nu1 "fdel $CR_IP dep.txt"
check "fdel stores the file on the CR" wait_for 10 same "$WORK/dep.orig" "$WORK/cr/cr_data_storage/$NU1_IP/dep.txt"
check "fdel removes the local copy" wait_for 5 missing "$WORK/nu1/dep.txt"
echo "a second version" > "$WORK/nu1/dep.txt"
say nu1 "fdel $CR_IP dep.txt"
check "a duplicate fdel is refused" wait_for 10 log_has nu1 "is already stored for you"
check "a refused fdel keeps the local copy" test -e "$WORK/nu1/dep.txt"
check "a refused fdel leaves the stored copy unchanged" same "$WORK/dep.orig" "$WORK/cr/cr_data_storage/$NU1_IP/dep.txt"
rm -f "$WORK/nu1/dep.txt"

say nu2 "seemyfiles $CR_IP"
check "seemyfiles does not show other users' files" wait_for 10 log_has nu2 "No files found."
say nu1 "seemyfiles $CR_IP"
check "seemyfiles shows your own files" wait_for 10 log_has nu1 "File: dep.txt"
say su "fsee $CR_IP"
check "fsee shows every file with its owner" wait_for 10 log_has su "| Owner: $NU1_IP"

say nu2 "fback $CR_IP dep.txt"
check "fback refuses someone else's file" wait_for 10 log_has nu2 "no file named 'dep.txt' is stored for you"
check "the CR keeps the file after a refused fback" test -e "$WORK/cr/cr_data_storage/$NU1_IP/dep.txt"
say nu1 "fback $CR_IP dep.txt"
check "fback returns the file intact" wait_for 10 same "$WORK/dep.orig" "$WORK/nu1/nu_downloads/dep.txt"
check "fback removes the file from the CR" wait_for 5 missing "$WORK/cr/cr_data_storage/$NU1_IP/dep.txt"

echo "== Input checks"
say nu1 "fnu $CR_IP big.bin"
check "a command aimed at the wrong role is refused" wait_for 10 log_has nu1 "is the Central Repository's address, not a Normal User's"
say nu1 "fback $CR_IP ../dep.txt"
check "a file name with a path is refused" wait_for 10 log_has nu1 "'../dep.txt' is not a valid file name."
say nu2 "fsee $CR_IP"
check "Normal Users have no fsee command" wait_for 10 log_has nu2 "Unknown command: 'fsee'"

echo "== Security"
raw_request $OUTSIDER_IP $NU1_IP "DBIN2 $WRONG_TOKEN PUT 4 evil" > /dev/null
check "a connection from outside the network is refused" wait_for 10 log_has nu1 "refused a connection from $OUTSIDER_IP"
reply=$(raw_request $NU2_IP $NU1_IP "DBIN2 $WRONG_TOKEN PUT 4 ../evil")
check "a request with a wrong session token is rejected" [ "$reply" = "ERR invalid session token" ]
reply=$(raw_request $NU2_IP $CR_IP "DBIN2 $WRONG_TOKEN CLEARDB")
check "cleardb with a wrong session token is rejected" [ "$reply" = "ERR invalid session token" ]
udp_send $OUTSIDER_IP $NU1_IP 8100 "DBIN2 TERMINATE $WRONG_TOKEN"
udp_send $SU_IP $NU1_IP 8100 "DBIN2 TERMINATE $WRONG_TOKEN"
check "spoofed terminate signals are logged" wait_for 10 log_has nu1 "with a wrong session token from $SU_IP"
check "spoofed terminate signals are ignored" alive nu1

echo "== Leaving and rejoining"
say nu2 "exit"
check "exit stops the Normal User" wait_for 10 gone nu2
check "the SU sees the Normal User leave" wait_for 10 log_has su "Normal User $NU2_IP left"
start nu2 $NU2_IP "$ROOT/Normal_User/nu"
joined_twice() { [ "$(log_count su "Normal User $NU2_IP joined")" -ge 2 ]; }
check "a restarted Normal User rejoins on its own" wait_for 15 joined_twice
say su "fnu $NU2_IP a.txt"
check "the rejoined Normal User receives files" wait_for 10 same "$WORK/su/a.txt" "$WORK/nu2/nu_recv_from_su/a (1).txt"

echo "== cleardb"
echo "to be cleared" > "$WORK/nu1/c1.txt"
say nu1 "fdel $CR_IP c1.txt"
check "a file is stored before cleardb" wait_for 10 test -e "$WORK/cr/cr_data_storage/$NU1_IP/c1.txt"
say su "cleardb $CR_IP"
check "cleardb reports what it removed" wait_for 10 log_has su "removed 1 record(s) and 1 file(s)"
check "cleardb deletes the stored files too" missing "$WORK/cr/cr_data_storage/$NU1_IP/c1.txt"

echo "== kall"
say su "kall"
check "kall stops the Super User" wait_for 15 gone su
check "kall stops the Central Repository" wait_for 15 gone cr
check "kall stops Normal User 1" wait_for 15 gone nu1
check "kall stops Normal User 2" wait_for 15 gone nu2

echo "== Repository restart"
echo "stored by an older version" > "$WORK/cr/cr_data_storage/${NU1_IP}_old.txt"
start cr $CR_IP "$ROOT/Central_Repository/cr"
check "files from the old storage layout are moved" wait_for 10 test -e "$WORK/cr/cr_data_storage/$NU1_IP/old.txt"
check "moved files get a database record" wait_for 10 log_has cr "moved 1 file(s) to the new layout, added 1 record(s)"
kill -TERM "${PID[cr]}"
check "the CR exits cleanly on SIGTERM" wait_for 10 gone cr

echo
if [ "$failures" -eq 0 ]; then
  echo "All end-to-end checks passed."
else
  echo "$failures end-to-end check(s) failed."
  exit 1
fi
