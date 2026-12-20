#!/usr/bin/env bash
# Runs the LAN tests (docs/development/testing.md#lan-tests) between this host, the client, and another Linux host of
# the network reached by ssh, the server: copies this tree to it (tracked and untracked files, not the ignored ones),
# builds aeronet-lan-server there, starts it, runs lan_test here against it, then stops it.
#
# Usage: scripts/lan-tests.sh [options] <ssh-host> [-- <lan_test arguments, --gtest_filter=... for instance>]
#
# Options:
#   --target HOST        address of the server for the client (default: the HostName of <ssh-host> for ssh)
#   --remote-dir DIR     source tree on the server, relative to its home directory (default: aeronet-lan)
#   --build-type TYPE    CMAKE_BUILD_TYPE of the server instead of the Release of the lan-server preset (Debug keeps the
#                        assertions)
#   --client-build DIR   build tree of lan_test here, with AERONET_BUILD_LAN_TESTS (default: build)
#   --port N             cleartext port of the server (default: 18080)
#   --tls-port N         TLS port of the server (default: 18443)
#   --netem "PARAMS"     tc netem parameters for the output of the server towards this host while the tests run, such
#                        as "delay 20ms 5ms" (needs 'sudo -n tc' on the server)
#   --require-zerocopy   fail, instead of skipping, the tests needing MSG_ZEROCOPY sends that the kernel does not copy
#   --no-sync            run the server already built, without copying the tree nor building

# The commands given to ssh are expanded here, on purpose.
# shellcheck disable=SC2029

set -euo pipefail

usage() {
  sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'
  exit 2
}

target='' remote_dir='aeronet-lan' build_type='' client_build='build' port=18080 tls_port=18443 netem=''
require_zerocopy=0 sync=1 ssh_host=''
while (($# > 0)); do
  case $1 in
  --target) target=$2; shift 2 ;;
  --remote-dir) remote_dir=$2; shift 2 ;;
  --build-type) build_type=$2; shift 2 ;;
  --client-build) client_build=$2; shift 2 ;;
  --port) port=$2; shift 2 ;;
  --tls-port) tls_port=$2; shift 2 ;;
  --netem) netem=$2; shift 2 ;;
  --require-zerocopy) require_zerocopy=1; shift ;;
  --no-sync) sync=0; shift ;;
  --) shift; break ;;
  -h | --help) usage ;;
  -*) echo "Unknown option $1" >&2; usage ;;
  *)
    [[ -z $ssh_host ]] || usage
    ssh_host=$1
    shift
    ;;
  esac
done
[[ -n $ssh_host ]] || usage

source_dir=$(cd "$(dirname "$0")/.." && pwd)
cd "$source_dir"
client_bin="$client_build/tests/lan/lan_test"
if [[ ! -f "$client_build/CMakeCache.txt" ]] || ! grep -q '^AERONET_BUILD_LAN_TESTS:BOOL=ON' "$client_build/CMakeCache.txt"; then
  echo "Configure $client_build with AERONET_BUILD_LAN_TESTS first: cmake --preset debug -D AERONET_BUILD_LAN_TESTS=ON for build/, or" \
    "cmake -S . -B $client_build -D AERONET_BUILD_LAN_TESTS=ON" >&2
  exit 2
fi
if [[ -z $target ]]; then
  target=$(ssh -G "$ssh_host" | awk '$1 == "hostname" { print $2 }')
fi
remote_dir_q=$(printf '%q' "$remote_dir")
server_bin="build-lan/tests/lan/aeronet-lan-server"

echo "== Building lan_test here ($client_build)"
cmake --build "$client_build" --target lan_test

if ((sync)); then
  echo "== Copying the tree to $ssh_host:$remote_dir"
  ssh "$ssh_host" "mkdir -p $remote_dir_q"
  git ls-files -z --cached --others --exclude-standard | rsync -a --from0 --files-from=- ./ "$ssh_host:$remote_dir/"
  echo "== Building aeronet-lan-server on $ssh_host (preset lan-server${build_type:+, $build_type})"
  # Configured once by the lan-server preset (Release, build-lan/), and again whenever the build type changes.
  desired_build_type=${build_type:-Release}
  configure="[ -f build-lan/build.ninja ] && grep -qxF $(printf '%q' "CMAKE_BUILD_TYPE:STRING=$desired_build_type") build-lan/CMakeCache.txt 2>/dev/null || cmake --preset lan-server"
  if [[ -n $build_type ]]; then
    configure+=" -D CMAKE_BUILD_TYPE=$(printf '%q' "$build_type")"
  fi
  ssh "$ssh_host" "cd $remote_dir_q && { $configure; } && cmake --build --preset lan-server"
fi

netem_dev=''
# shellcheck disable=SC2317 # called by the EXIT trap
cleanup() {
  local status=$?
  if [[ -n $netem_dev ]]; then
    # shellcheck disable=SC2029
    ssh "$ssh_host" "sudo -n tc qdisc del dev $(printf '%q' "$netem_dev") root" || echo "Warning: could not remove the netem qdisc of $netem_dev on $ssh_host" >&2
  fi
  if [[ -n ${server_pid:-} ]]; then
    echo "== Stopping the server (its log: $ssh_host:$remote_dir/lan-server.log)"
    # shellcheck disable=SC2029
    ssh "$ssh_host" "kill -TERM $server_pid 2>/dev/null; for i in \$(seq 50); do kill -0 $server_pid 2>/dev/null || break; sleep 0.2; done; tail -n 20 $remote_dir_q/lan-server.log"
  fi
  exit "$status"
}
trap cleanup EXIT

echo "== Starting the server on $ssh_host"
# Only the server in the background, its output in the log: ssh returns once it has the PID.
server_pid=$(ssh "$ssh_host" "cd $remote_dir_q && { echo \"locked memory limit: \$(ulimit -l) KiB\" > lan-server.log; \
  nohup $server_bin --port $port --tls-port $tls_port >> lan-server.log 2>&1 < /dev/null & echo \$!; }")
for _ in $(seq 50); do
  if (exec 3<>"/dev/tcp/$target/$port") 2>/dev/null; then
    break
  fi
  sleep 0.2
done
# shellcheck disable=SC2029
ssh "$ssh_host" "head -n 5 $remote_dir_q/lan-server.log"
if ! (exec 3<>"/dev/tcp/$target/$port") 2>/dev/null; then
  echo "Cannot connect to $target:$port: is the port open in the firewall of the server?" \
    "(Fedora: sudo firewall-cmd --add-port=$port/tcp --add-port=$tls_port/tcp)" >&2
  exit 1
fi

if [[ -n $netem ]]; then
  # The device of the server towards this host, as it sees it.
  client_ip=$(ssh "$ssh_host" 'echo "${SSH_CLIENT%% *}"')
  dev=$(ssh "$ssh_host" "ip -o route get $(printf '%q' "$client_ip")" | awk '{ for (i = 1; i < NF; ++i) if ($i == "dev") print $(i + 1) }')
  if [[ -z $dev ]]; then
    echo "Could not determine the network interface of $ssh_host towards $client_ip" >&2
    exit 1
  fi
  echo "== netem on $ssh_host ($dev): $netem"
  # shellcheck disable=SC2029
  ssh "$ssh_host" "sudo -n tc qdisc replace dev $(printf '%q' "$dev") root netem $netem"
  netem_dev=$dev
fi

echo "== Running lan_test against $target"
status=0
AERONET_LAN_HOST=$target AERONET_LAN_PORT=$port AERONET_LAN_TLS_PORT=$tls_port \
  AERONET_LAN_REQUIRE_ZEROCOPY=$require_zerocopy "$client_bin" "$@" || status=$?
exit "$status"
