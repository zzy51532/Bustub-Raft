#!/usr/bin/env bash
#
# netns_netem.sh — kernel-level network fault backend for the week-3 chaos lab.
#
# Creates three network namespaces (one per Raft node) connected through a Linux
# bridge with veth pairs, and injects faults with the kernel `tc` netem qdisc:
#
#   host (10.10.0.254/24 on bridge b<tag>)
#     +-- v<tag>h0 --- b<tag> --- v<tag>h1 --- ...      (host side veths)
#   ns c<tag>n0: v<tag>n0 10.10.0.1/24
#   ns c<tag>n1: v<tag>n1 10.10.0.2/24
#   ns c<tag>n2: v<tag>n2 10.10.0.3/24
#
# Faults:
#   * `netem <tag> all <spec>` replaces the root qdisc of every node's
#     namespace-side veth with `netem <spec>` (e.g. `delay 100ms 20ms` or
#     `delay 10ms loss 5% reorder 10% duplicate 1%`).  This is egress from the
#     node, so it applies to every packet a node sends (inter-node Raft traffic
#     as well as replies to the host client).
#   * `partition <tag> <node>` isolates one node from the other two nodes only,
#     leaving host<->node management traffic (client, metrics, raftctl) intact.
#     On the node's namespace-side veth a prio qdisc sends packets whose
#     destination is one of the other two node IPs to a `netem loss 100%` band
#     (u32 filter, `match ip dst`).  On the host-side veth of the same node a
#     second prio qdisc sends packets whose source is one of the other two node
#     IPs to `netem loss 100%` (u32 filter, `match ip src`).  Everything else
#     (default prio band) is untouched.  `heal <tag> <node>` deletes both roots.
#   * iptables/nft are not required (and are not installed on this WSL image).
#
# Naming: <tag> is 1-8 lowercase alphanumerics.  Interface names are <= 12 chars
# (IFNAMSIZ limit 15).  Only one lab with a given tag/base subnet may exist.
#
# Usage:
#   netns_netem.sh describe <tag> [octet]
#   netns_netem.sh probe
#   netns_netem.sh setup <tag> [octet]
#   netns_netem.sh teardown <tag>
#   netns_netem.sh netem <tag> <all|0,1,2> <netem args...>
#   netns_netem.sh clear <tag> <all|0,1,2>
#   netns_netem.sh partition <tag> <node>
#   netns_netem.sh heal <tag> <node>
#   netns_netem.sh dump <tag> [octet]
#   netns_netem.sh selftest <tag> [octet]
#
# Exit codes: 0 ok, 1 operation failed, 2 usage error, 3 SKIP (environment does
# not allow netns/tc netem: missing root/CAP_NET_ADMIN/ip/tc/kernel support).
#
# This script is called by scripts/chaos/run_chaos.py --network netns and can be
# used standalone for feasibility checks (`probe`) and a quick `selftest`.
#
set -uo pipefail

IP_BIN="${NETNS_IP_BIN:-ip}"
TC_BIN="${NETNS_TC_BIN:-tc}"
DEFAULT_OCTET=10

usage() {
  sed -n '/^# Usage:/,/^# This script/p' "$0" | sed 's/^# \{0,1\}//'
}

log() { printf 'netns_netem: %s\n' "$*"; }
err() { printf 'netns_netem: %s\n' "$*" >&2; }
die() { err "$*"; exit 1; }
skip() { printf 'SKIP: %s\n' "$*"; exit 3; }

need_root() {
  [ "$(id -u)" -eq 0 ] || skip "no root/CAP_NET_ADMIN: netns/tc need uid 0 (run under 'wsl -u root' or as root)"
}

need_tools() {
  command -v "$IP_BIN" >/dev/null 2>&1 || skip "missing ip (iproute2): $IP_BIN"
  command -v "$TC_BIN" >/dev/null 2>&1 || skip "missing tc (iproute2): $TC_BIN"
}

valid_tag() {
  [[ "${1:-}" =~ ^[a-z0-9]{1,8}$ ]] || { err "invalid tag '$1' (need 1-8 lowercase alphanumerics)"; exit 2; }
}

valid_octet() {
  [[ "${1:-}" =~ ^[0-9]+$ ]] && [ "$1" -ge 1 ] && [ "$1" -le 250 ] ||
    { err "invalid second octet '$1' (need 1..250, base is 10.<octet>.0.0/24)"; exit 2; }
}

valid_node() {
  [[ "${1:-}" =~ ^[0-2]$ ]] || { err "invalid node '$1' (need 0, 1 or 2)"; exit 2; }
}

# ---- deterministic naming (mirrored in run_chaos.py's describe parsing) ----------
ns_name() { printf 'c%sn%s' "$TAG" "$1"; }
ns_veth() { printf 'v%sn%s' "$TAG" "$1"; }
host_veth() { printf 'v%sh%s' "$TAG" "$1"; }
br_name() { printf 'b%s' "$TAG"; }
node_ip() { printf '%s.0.%s' "$BASE" "$(( $1 + 1 ))"; }
host_ip() { printf '%s.0.254' "$BASE"; }

# ---- describe -------------------------------------------------------------------
cmd_describe() {
  TAG="${1:-}"
  OCTET="${2:-$DEFAULT_OCTET}"
  valid_tag "$TAG"
  valid_octet "$OCTET"
  BASE="10.$OCTET"
  printf '{"tag":"%s","octet":%s,"base":"%s","cidr":"%s.0.0/24","bridge":"%s","host":"%s","nodes":[' \
    "$TAG" "$OCTET" "$BASE" "$BASE" "$(br_name)" "$(host_ip)"
  local i
  for i in 0 1 2; do
    [ "$i" -gt 0 ] && printf ','
    printf '{"id":%s,"ns":"%s","ns_veth":"%s","host_veth":"%s","ip":"%s"}' \
      "$i" "$(ns_name "$i")" "$(ns_veth "$i")" "$(host_veth "$i")" "$(node_ip "$i")"
  done
  printf ']}\n'
}

# ---- probe ----------------------------------------------------------------------
cmd_probe() {
  need_root
  need_tools
  local pt="p$$"
  # Keep probe names short and independent of any run tag.
  local pns="c${pt}n0"
  local pv="v${pt}n0" ph="v${pt}h0" pv2="v${pt}n1" ph2="v${pt}h1" pbr="b${pt}"

  if ! "$IP_BIN" netns add "$pns" 2>/tmp/netns_probe_err.$$; then
    local reason; reason="$(cat /tmp/netns_probe_err.$$ 2>/dev/null)"; rm -f /tmp/netns_probe_err.$$
    skip "ip netns add failed (no CAP_SYS_ADMIN / netns support): ${reason:-unknown}"
  fi
  rm -f /tmp/netns_probe_err.$$
  if ! "$IP_BIN" netns exec "$pns" true 2>/dev/null; then
    "$IP_BIN" netns del "$pns" 2>/dev/null
    skip "ip netns exec failed (network namespace unusable)"
  fi

  # veth + bridge creation (the topology setup needs both)
  if ! "$IP_BIN" link add "$pv" type veth peer name "$ph" 2>/dev/null; then
    "$IP_BIN" netns del "$pns" 2>/dev/null
    skip "veth pair creation not supported"
  fi
  if ! "$IP_BIN" link add name "$pbr" type bridge 2>/dev/null; then
    "$IP_BIN" link del "$pv" 2>/dev/null
    "$IP_BIN" netns del "$pns" 2>/dev/null
    skip "bridge creation not supported"
  fi

  # tc netem on a veth (does not disturb host loopback/ethernet)
  local netem_ok=1 filter_ok=1
  if ! "$TC_BIN" qdisc replace dev "$ph" root netem delay 1ms 2>/dev/null ||
     ! "$TC_BIN" qdisc show dev "$ph" 2>/dev/null | grep -q 'qdisc netem'; then
    netem_ok=0
  fi
  if [ "$netem_ok" -eq 1 ]; then
    if ! "$TC_BIN" qdisc replace dev "$ph" root handle 1: prio bands 4 \
         priomap 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 2>/dev/null ||
       ! "$TC_BIN" qdisc add dev "$ph" parent 1:4 handle 40: netem loss 100% 2>/dev/null ||
       ! "$TC_BIN" filter add dev "$ph" protocol ip parent 1:0 prio 1 u32 \
         match ip dst 10.255.255.1/32 flowid 1:4 2>/dev/null ||
       ! "$TC_BIN" filter show dev "$ph" 2>/dev/null | grep -q 'u32'; then
      filter_ok=0
    fi
  fi

  # cleanup probe resources (ignore errors)
  "$TC_BIN" qdisc del dev "$ph" root 2>/dev/null
  "$IP_BIN" link del "$pbr" 2>/dev/null
  "$IP_BIN" link del "$pv" 2>/dev/null
  "$IP_BIN" netns del "$pns" 2>/dev/null

  [ "$netem_ok" -eq 1 ] || skip "tc netem qdisc not supported on veth (kernel module sch_netem missing?)"
  [ "$filter_ok" -eq 1 ] || skip "tc prio/u32 filter not supported (kernel modules sch_prio/cls_u32 missing?)"

  local kver; kver="$(uname -r 2>/dev/null || echo unknown)"
  printf 'PROBE: OK root=yes netns=yes veth=yes bridge=yes tc_netem=yes tc_u32=yes kernel=%s iproute2=(%s; %s)\n' \
    "$kver" "$("$IP_BIN" -V 2>&1 | head -1)" "$("$TC_BIN" -V 2>&1 | head -1)"
  return 0
}

# ---- teardown -------------------------------------------------------------------
cmd_teardown() {
  TAG="${1:-}"
  valid_tag "$TAG"
  BASE="10.10"
  local i ns nv hv br
  br="$(br_name)"
  for i in 0 1 2; do
    ns="$(ns_name "$i")"; nv="$(ns_veth "$i")"; hv="$(host_veth "$i")"
    if "$IP_BIN" netns list 2>/dev/null | awk '{print $1}' | grep -qx "$ns"; then
      "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc del dev "$nv" root 2>/dev/null || true
      "$IP_BIN" netns del "$ns" 2>/dev/null || true
    fi
    "$IP_BIN" link del "$hv" 2>/dev/null || true
  done
  "$IP_BIN" link del "$br" 2>/dev/null || true
  log "teardown: tag=$TAG ok"
  return 0
}

# ---- setup ----------------------------------------------------------------------
cmd_setup() {
  TAG="${1:-}"
  OCTET="${2:-$DEFAULT_OCTET}"
  valid_tag "$TAG"
  valid_octet "$OCTET"
  need_root
  need_tools
  BASE="10.$OCTET"
  local br hip i ns nv hv ip
  br="$(br_name)"; hip="$(host_ip)"

  # Refuse to clobber an existing lab with the same names or route/subnet.
  for i in 0 1 2; do
    if "$IP_BIN" netns list 2>/dev/null | awk '{print $1}' | grep -qx "$(ns_name "$i")"; then
      die "netns $(ns_name "$i") already exists; run 'netns_netem.sh teardown $TAG' first"
    fi
  done
  if "$IP_BIN" link show dev "$br" >/dev/null 2>&1; then
    die "bridge $br already exists; run 'netns_netem.sh teardown $TAG' first"
  fi
  if "$IP_BIN" route show "$BASE.0.0/24" 2>/dev/null | grep -q .; then
    die "a route for $BASE.0.0/24 already exists; use another octet or clean up first"
  fi

  # Roll back any partial setup on failure.
  setup_fail() {
    err "setup failed: $*"
    cmd_teardown "$TAG" >/dev/null 2>&1 || true
    exit 1
  }

  "$IP_BIN" link add name "$br" type bridge 2>/dev/null || setup_fail "cannot create bridge $br"
  "$IP_BIN" link set "$br" up 2>/dev/null || setup_fail "cannot bring up bridge $br"
  "$IP_BIN" addr add "$hip/24" dev "$br" 2>/dev/null || setup_fail "cannot assign $hip/24 to $br"

  for i in 0 1 2; do
    ns="$(ns_name "$i")"; nv="$(ns_veth "$i")"; hv="$(host_veth "$i")"; ip="$(node_ip "$i")"
    "$IP_BIN" netns add "$ns" 2>/dev/null || setup_fail "ip netns add $ns failed"
    "$IP_BIN" link add "$nv" type veth peer name "$hv" 2>/dev/null || setup_fail "veth $nv/$hv failed"
    "$IP_BIN" link set "$nv" netns "$ns" 2>/dev/null || setup_fail "move $nv into $ns failed"
    "$IP_BIN" link set "$hv" master "$br" 2>/dev/null || setup_fail "enslave $hv to $br failed"
    "$IP_BIN" link set "$hv" up 2>/dev/null || setup_fail "up $hv failed"
    "$IP_BIN" netns exec "$ns" "$IP_BIN" link set lo up 2>/dev/null || setup_fail "up lo in $ns failed"
    "$IP_BIN" netns exec "$ns" "$IP_BIN" addr add "$ip/24" dev "$nv" 2>/dev/null ||
      setup_fail "addr $ip/24 on $nv in $ns failed"
    "$IP_BIN" netns exec "$ns" "$IP_BIN" link set "$nv" up 2>/dev/null || setup_fail "up $nv in $ns failed"
    # Verify the namespace has a route to the host bridge address.
    "$IP_BIN" netns exec "$ns" "$IP_BIN" route get "$hip" >/dev/null 2>&1 ||
      setup_fail "no route from $ns to host $hip"
  done

  # Verify host-side reachability at the routing layer (no packets sent).
  "$IP_BIN" route get "$(node_ip 0)" >/dev/null 2>&1 || setup_fail "host has no route to $(node_ip 0)"
  log "setup: tag=$TAG base=$BASE.0.0/24 bridge=$br host=$hip node_ips=$(node_ip 0),$(node_ip 1),$(node_ip 2) ok"
  return 0
}

# ---- netem on node egress -------------------------------------------------------
cmd_netem() {
  TAG="${1:-}"
  local nodes="${2:-}"
  shift 2 || true
  valid_tag "$TAG"
  [ "$#" -ge 1 ] || die "netem: missing netem arguments (e.g. 'delay 100ms 20ms')"
  need_root
  need_tools
  BASE="10.10"
  local i ns nv
  local list=()
  if [ "$nodes" = "all" ]; then list=(0 1 2); else IFS=',' read -r -a list <<<"$nodes"; fi
  for i in "${list[@]}"; do
    valid_node "$i"
    ns="$(ns_name "$i")"; nv="$(ns_veth "$i")"
    "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc replace dev "$nv" root netem "$@" 2>/dev/null ||
      die "netem: tc qdisc replace dev $nv root netem $* failed in $ns"
    printf 'netem: node=%s ns=%s dev=%s spec=netem %s\n' "$i" "$ns" "$nv" "$*"
  done
  return 0
}

# ---- clear node egress qdisc ----------------------------------------------------
cmd_clear() {
  TAG="${1:-}"
  local nodes="${2:-all}"
  valid_tag "$TAG"
  need_root
  need_tools
  BASE="10.10"
  local i ns nv
  local list=()
  if [ "$nodes" = "all" ]; then list=(0 1 2); else IFS=',' read -r -a list <<<"$nodes"; fi
  for i in "${list[@]}"; do
    valid_node "$i"
    ns="$(ns_name "$i")"; nv="$(ns_veth "$i")"
    "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc del dev "$nv" root 2>/dev/null || true
    printf 'clear: node=%s ns=%s dev=%s\n' "$i" "$ns" "$nv"
  done
  return 0
}

# ---- partition one node from the other two (host path preserved) ----------------
cmd_partition() {
  TAG="${1:-}"
  local target="${2:-}"
  valid_tag "$TAG"
  valid_node "$target"
  need_root
  need_tools
  BASE="10.10"
  local ns nv hv ip peers=() p
  ns="$(ns_name "$target")"; nv="$(ns_veth "$target")"; hv="$(host_veth "$target")"
  local i
  for i in 0 1 2; do [ "$i" -ne "$target" ] && peers+=("$(node_ip "$i")"); done

  # Namespace-side egress: packets from the isolated node to the other nodes.
  "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc del dev "$nv" root 2>/dev/null || true
  "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc add dev "$nv" root handle 1: prio bands 4 \
    priomap 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 2>/dev/null ||
    die "partition: add prio qdisc on $nv in $ns failed"
  "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc add dev "$nv" parent 1:4 handle 40: netem loss 100% 2>/dev/null ||
    die "partition: add netem loss 100% band on $nv in $ns failed"
  for p in "${peers[@]}"; do
    "$IP_BIN" netns exec "$ns" "$TC_BIN" filter add dev "$nv" protocol ip parent 1:0 prio 1 u32 \
      match ip dst "$p/32" flowid 1:4 2>/dev/null ||
      die "partition: add u32 filter dst $p on $nv in $ns failed"
    printf 'partition: node=%s side=ns dev=%s match=ip dst %s/32 action=netem loss 100%%\n' "$target" "$nv" "$p"
  done

  # Host-side egress towards the isolated node: packets from the other nodes.
  "$TC_BIN" qdisc del dev "$hv" root 2>/dev/null || true
  "$TC_BIN" qdisc add dev "$hv" root handle 1: prio bands 4 \
    priomap 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 2>/dev/null ||
    die "partition: add prio qdisc on host veth $hv failed"
  "$TC_BIN" qdisc add dev "$hv" parent 1:4 handle 40: netem loss 100% 2>/dev/null ||
    die "partition: add netem loss 100% band on host veth $hv failed"
  for p in "${peers[@]}"; do
    "$TC_BIN" filter add dev "$hv" protocol ip parent 1:0 prio 1 u32 \
      match ip src "$p/32" flowid 1:4 2>/dev/null ||
      die "partition: add u32 filter src $p on host veth $hv failed"
    printf 'partition: node=%s side=host dev=%s match=ip src %s/32 action=netem loss 100%%\n' "$target" "$hv" "$p"
  done

  # Verify the rules are really installed.
  "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc show dev "$nv" 2>/dev/null | grep -q 'qdisc netem' &&
    "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc show dev "$nv" 2>/dev/null | grep -q 'loss 100%' ||
    die "partition: verification failed: netem loss 100% not present on $nv"
  "$TC_BIN" qdisc show dev "$hv" 2>/dev/null | grep -q 'qdisc netem' &&
    "$TC_BIN" qdisc show dev "$hv" 2>/dev/null | grep -q 'loss 100%' ||
    die "partition: verification failed: netem loss 100% not present on $hv"
  "$IP_BIN" netns exec "$ns" "$TC_BIN" -j filter show dev "$nv" 2>/dev/null | grep -q '"flowid":"1:4"' ||
    die "partition: verification failed: no dst filters on $nv"
  "$TC_BIN" -j filter show dev "$hv" 2>/dev/null | grep -q '"flowid":"1:4"' ||
    die "partition: verification failed: no src filters on $hv"
  log "partition: node=$target isolated from peers ${peers[*]} (host path preserved) ok"
  return 0
}

# ---- heal a partition (removes both roots for that node) -------------------------
cmd_heal() {
  TAG="${1:-}"
  local target="${2:-}"
  valid_tag "$TAG"
  valid_node "$target"
  need_root
  need_tools
  BASE="10.10"
  local ns nv hv
  ns="$(ns_name "$target")"; nv="$(ns_veth "$target")"; hv="$(host_veth "$target")"
  "$IP_BIN" netns exec "$ns" "$TC_BIN" qdisc del dev "$nv" root 2>/dev/null || true
  "$TC_BIN" qdisc del dev "$hv" root 2>/dev/null || true
  printf 'heal: node=%s ns=%s devs=%s,%s\n' "$target" "$ns" "$nv" "$hv"
  return 0
}

# ---- JSON dump of qdisc/filter config and tc counters ----------------------------
cmd_dump() {
  TAG="${1:-}"
  OCTET="${2:-$DEFAULT_OCTET}"
  valid_tag "$TAG"
  valid_octet "$OCTET"
  need_root
  need_tools
  BASE="10.$OCTET"
  local i ns nv hv ip nsq hq nf hf first=1
  printf '{"tag":"%s","octet":%s,"base":"%s","bridge":"%s","host":"%s","nodes":[' \
    "$TAG" "$OCTET" "$BASE" "$(br_name)" "$(host_ip)"
  for i in 0 1 2; do
    ns="$(ns_name "$i")"; nv="$(ns_veth "$i")"; hv="$(host_veth "$i")"; ip="$(node_ip "$i")"
    nsq="$("$IP_BIN" netns exec "$ns" "$TC_BIN" -j -s qdisc show dev "$nv" 2>/dev/null)"
    hq="$("$TC_BIN" -j -s qdisc show dev "$hv" 2>/dev/null)"
    nf="$("$IP_BIN" netns exec "$ns" "$TC_BIN" -j filter show dev "$nv" 2>/dev/null)"
    hf="$("$TC_BIN" -j filter show dev "$hv" 2>/dev/null)"
    [ -n "$nsq" ] || nsq='[]'
    [ -n "$hq" ] || hq='[]'
    [ -n "$nf" ] || nf='[]'
    [ -n "$hf" ] || hf='[]'
    [ "$first" -eq 1 ] || printf ','
    first=0
    printf '{"id":%s,"ns":"%s","ns_veth":"%s","host_veth":"%s","ip":"%s","ns_qdisc":%s,"host_qdisc":%s,"ns_filters":%s,"host_filters":%s}' \
      "$i" "$ns" "$nv" "$hv" "$ip" "$nsq" "$hq" "$nf" "$hf"
  done
  printf ']}\n'
  return 0
}

# ---- selftest: standalone end-to-end sanity of the netns + tc backend ------------
cmd_selftest() {
  TAG="${1:-}"
  OCTET="${2:-$DEFAULT_OCTET}"
  valid_tag "$TAG"
  valid_octet "$OCTET"
  need_root
  need_tools
  command -v ping >/dev/null 2>&1 || skip "ping not installed (needed by selftest)"
  BASE="10.$OCTET"
  cmd_setup "$TAG" "$OCTET" || exit 1
  trap 'cmd_teardown "$TAG" >/dev/null 2>&1 || true' EXIT
  local failures=0 i
  ping_ok() { timeout 2 ping -c 1 -W 1 "$@" >/dev/null 2>&1; }
  ping_ns() { local ns="$1"; shift; "$IP_BIN" netns exec "$ns" timeout 2 ping -c 1 -W 1 "$@" >/dev/null 2>&1; }

  echo "selftest: baseline connectivity"
  for i in 0 1 2; do
    if ping_ok "$(node_ip "$i")"; then echo "  host->node$i OK"; else echo "  host->node$i FAIL"; failures=$((failures + 1)); fi
    if ping_ns "$(ns_name "$i")" "$(host_ip)"; then echo "  node$i->host OK"; else echo "  node$i->host FAIL"; failures=$((failures + 1)); fi
  done
  for pair in "0 1" "0 2" "1 2"; do
    set -- $pair
    if ping_ns "$(ns_name "$1")" "$(node_ip "$2")"; then echo "  node$1->node$2 OK"; else echo "  node$1->node$2 FAIL"; failures=$((failures + 1)); fi
  done

  echo "selftest: partition node 0 (100% loss between node 0 and {node 1,node 2}; host path kept)"
  cmd_partition "$TAG" 0 || failures=$((failures + 1))
  for target in 1 2; do
    if ping_ns "$(ns_name 0)" "$(node_ip "$target")"; then echo "  node0->node$target FAIL (should be blocked)"; failures=$((failures + 1)); else echo "  node0->node$target BLOCKED (expected)"; fi
  done
  if ping_ok "$(node_ip 0)"; then echo "  host->node0 OK (expected)"; else echo "  host->node0 FAIL (should stay reachable)"; failures=$((failures + 1)); fi
  if ping_ns "$(ns_name 0)" "$(host_ip)"; then echo "  node0->host OK (expected)"; else echo "  node0->host FAIL (should stay reachable)"; failures=$((failures + 1)); fi
  if ping_ns "$(ns_name 1)" "$(node_ip 2)"; then echo "  node1->node2 OK (expected)"; else echo "  node1->node2 FAIL (majority path should stay reachable)"; failures=$((failures + 1)); fi
  cmd_heal "$TAG" 0 >/dev/null || failures=$((failures + 1))
  if ping_ns "$(ns_name 0)" "$(node_ip 1)"; then echo "  node0->node1 OK after heal"; else echo "  node0->node1 FAIL after heal"; failures=$((failures + 1)); fi

  echo "selftest: netem delay 100ms 20ms on all node egress"
  cmd_netem "$TAG" all delay 100ms 20ms >/dev/null || failures=$((failures + 1))
  if ping_ns "$(ns_name 0)" "$(node_ip 1)"; then echo "  node0->node1 OK under netem delay"; else echo "  node0->node1 FAIL under netem delay"; failures=$((failures + 1)); fi
  echo "selftest: netem loss 5% reorder 10% duplicate 1% (with 10ms base delay) on all node egress"
  cmd_netem "$TAG" all delay 10ms loss 5% reorder 10% duplicate 1% >/dev/null || failures=$((failures + 1))
  if ping_ns "$(ns_name 0)" "$(node_ip 1)"; then echo "  node0->node1 OK under loss/reorder/dup (ping may still drop a packet)"; else echo "  node0->node1 ping dropped/failed under loss (expected possible)"; fi
  echo "selftest: tc dump (summary)"
  cmd_dump "$TAG" "$OCTET" | python3 -c '
import json, sys
d = json.load(sys.stdin)
for n in d["nodes"]:
    nid = n["id"]
    for side, devkey in (("ns_qdisc", "ns_veth"), ("host_qdisc", "host_veth")):
        dev = n[devkey]
        for q in n.get(side, []):
            opts = q.get("options", {})
            desc = ",".join("%s=%s" % (k, v) for k, v in opts.items() if k in ("delay", "loss-random", "duplicate", "reorder", "limit"))
            print("  node%s %s dev=%s kind=%s %s packets=%s drops=%s bytes=%s" % (
                nid, side, dev, q.get("kind"), desc, q.get("packets"), q.get("drops"), q.get("bytes")))
    for side in ("ns_filters", "host_filters"):
        print("  node%s %s count=%s" % (nid, side, len(n.get(side, []))))
' || failures=$((failures + 1))

  cmd_teardown "$TAG" >/dev/null || true
  if [ "$failures" -eq 0 ]; then
    echo "SELFTEST: PASS (tag=$TAG octet=$OCTET)"
    return 0
  fi
  echo "SELFTEST: FAIL (failures=$failures, tag=$TAG octet=$OCTET)"
  return 1
}

# ---- dispatch -------------------------------------------------------------------
[ "$#" -ge 1 ] || { usage >&2; exit 2; }
cmd="$1"; shift
case "$cmd" in
  describe) cmd_describe "$@" ;;
  probe) cmd_probe "$@" ;;
  setup) cmd_setup "$@" ;;
  teardown) cmd_teardown "$@" ;;
  netem) cmd_netem "$@" ;;
  clear) cmd_clear "$@" ;;
  partition) cmd_partition "$@" ;;
  heal) cmd_heal "$@" ;;
  dump) cmd_dump "$@" ;;
  selftest) cmd_selftest "$@" ;;
  -h|--help) usage; exit 0 ;;
  *) err "unknown command: $cmd"; usage >&2; exit 2 ;;
esac
