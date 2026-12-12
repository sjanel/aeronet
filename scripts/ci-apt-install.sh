#!/usr/bin/env bash
# Installs Ubuntu packages on a GitHub Actions runner without risking a frozen job.
#
# A plain 'apt update && apt install' has no overall time limit: a mirror that stalls mid-transfer
# (typically azure.archive.ubuntu.com, first entry of the runner mirror list) blocks the job until the
# 6h job limit. Here every network phase is bounded by 'timeout' and retried, and after a failed attempt
# the Azure mirror is dropped from the mirror list so that retries go to archive.ubuntu.com.
# A package index refresh can succeed without fetching anything from the Ubuntu archive (seen on a fresh
# runner: only packages.microsoft.com was listed, every package was then 'Unable to locate'). So the index
# is checked after each refresh, and a failed download triggers a new refresh, not just a new download.
# Packages are downloaded first, then installed from the local cache, so a timeout never interrupts dpkg.
#
# The package index is refreshed once per job (the marker lives in RUNNER_TEMP, cleaned between jobs),
# so several steps of the same job can call this script cheaply.
#
# Usage: scripts/ci-apt-install.sh [--llvm <version>] [package...]
#   --llvm <version>  add the apt.llvm.org repository of this LLVM version and install the same toolchain
#                     packages as the official llvm.sh script (clang, lldb, lld, clangd)

set -euo pipefail

readonly max_attempts=3
readonly update_timeout=120
readonly download_timeout=300
readonly install_timeout=900
readonly mirror_list=/etc/apt/apt-mirrors.txt
readonly updated_marker="${RUNNER_TEMP:-/tmp}/.ci-apt-updated"

llvm_version=''
packages=()
while (($# > 0)); do
  case "$1" in
  --llvm)
    llvm_version="$2"
    shift 2
    ;;
  *)
    packages+=("$1")
    shift
    ;;
  esac
done

# Runs apt-get as root, killed after the given number of seconds. timeout signals its whole process
# group, so the apt download method subprocesses are killed too.
AptGet() {
  local seconds="$1"
  shift
  sudo DEBIAN_FRONTEND=noninteractive timeout --kill-after=30 "$seconds" apt-get -y "$@"
}

# True when apt knows a package index of the Ubuntu archive (or a mirror of it).
HasUbuntuIndex() {
  # Not piped to 'grep -q': it exits at the first match, and pipefail reports the SIGPIPE of apt-cache.
  [[ $(apt-cache policy 2>/dev/null) == *o=Ubuntu* ]]
}

# Adds the Ubuntu archive explicitly when the runner image lists none, so that a broken mirror list cannot
# leave the job without base packages.
AddUbuntuFallbackSource() {
  local codename uri
  # shellcheck source=/dev/null
  codename=$(. /etc/os-release && echo "$VERSION_CODENAME")
  if [[ $(dpkg --print-architecture) == amd64 ]]; then
    uri=http://archive.ubuntu.com/ubuntu
  else
    uri=http://ports.ubuntu.com/ubuntu-ports
  fi
  echo "::warning::No Ubuntu archive in the apt package index, adding $uri" >&2
  sudo tee /etc/apt/sources.list.d/ci-ubuntu-fallback.sources >/dev/null <<SOURCES
Types: deb
URIs: $uri
Suites: $codename $codename-updates $codename-security
Components: main universe
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
SOURCES
}

# Prints what apt knows about its sources, to diagnose an index without the Ubuntu archive.
DumpAptSources() {
  {
    echo "--- apt sources"
    ls -l /etc/apt/sources.list /etc/apt/sources.list.d 2>&1 || true
    cat "$mirror_list" 2>&1 || true
    grep -hE '^(URIs|Suites|Enabled)' /etc/apt/sources.list.d/*.sources 2>&1 || true
    echo "--- end apt sources"
  } >&2
}

# Refreshes the package index, retrying after a failure or a timeout, then makes sure it lists the Ubuntu
# archive (a refresh that fetched nothing from it falls back to archive.ubuntu.com).
RefreshIndex() {
  AptGetWithRetries "$update_timeout" update
  if ! HasUbuntuIndex; then
    DumpAptSources
    AddUbuntuFallbackSource
    AptGetWithRetries "$update_timeout" update
    if ! HasUbuntuIndex; then
      echo "::error::apt package index has no Ubuntu archive after refresh" >&2
      return 1
    fi
  fi
  touch "$updated_marker"
}

# Runs a network-bound apt-get phase, retrying it after a failure or a timeout.
AptGetWithRetries() {
  local seconds="$1"
  shift
  local attempt
  for ((attempt = 1; ; ++attempt)); do
    if AptGet "$seconds" "$@"; then
      return 0
    fi
    if ((attempt == max_attempts)); then
      echo "::error::'apt-get $*' failed after $max_attempts attempts" >&2
      return 1
    fi
    echo "::warning::'apt-get $*' failed or timed out after ${seconds}s (attempt $attempt/$max_attempts), retrying" >&2
    if [[ -f $mirror_list ]] && grep -q 'azure\.archive\.ubuntu\.com' "$mirror_list"; then
      echo "Dropping azure.archive.ubuntu.com from $mirror_list" >&2
      sudo sed -i '/azure\.archive\.ubuntu\.com/d' "$mirror_list"
    fi
    sleep $((attempt * 10))
  done
}

# Give up on a connection after 30s without data, so that apt retries or moves to the next mirror early.
sudo tee /etc/apt/apt.conf.d/99-ci-network >/dev/null <<'EOF'
Acquire::Retries "3";
Acquire::http::Timeout "30";
Acquire::https::Timeout "30";
EOF

# Drop the Microsoft repository of the runner image: no job installs from it, and it answers 403 to some
# runners, which fails the whole refresh.
sudo find /etc/apt/sources.list.d -type f -exec grep -q 'packages\.microsoft\.com/ubuntu/' {} \; -print -delete

if [[ -n $llvm_version ]]; then
  # Same key and repository as https://apt.llvm.org/llvm.sh, without its unbounded apt-get calls.
  # shellcheck source=/dev/null
  codename=$(. /etc/os-release && echo "$VERSION_CODENAME")
  curl -fsSL --retry 5 --retry-all-errors --connect-timeout 15 --max-time 60 https://apt.llvm.org/llvm-snapshot.gpg.key |
    sudo tee /etc/apt/trusted.gpg.d/apt.llvm.org.asc >/dev/null
  echo "deb http://apt.llvm.org/$codename/ llvm-toolchain-$codename-$llvm_version main" |
    sudo tee "/etc/apt/sources.list.d/llvm-toolchain-$llvm_version.list" >/dev/null
  packages+=("clang-$llvm_version" "lldb-$llvm_version" "lld-$llvm_version" "clangd-$llvm_version")
  # The new repository needs a fresh index.
  rm -f "$updated_marker"
fi

if [[ ! -f $updated_marker ]]; then
  RefreshIndex
fi

if ((${#packages[@]} > 0)); then
  # A stale or partial index is the usual reason a download fails 'Unable to locate' or with a 404:
  # refresh it before giving up, in addition to the retries of the download itself.
  if ! AptGetWithRetries "$download_timeout" install --download-only "${packages[@]}"; then
    DumpAptSources
    rm -f "$updated_marker"
    RefreshIndex
    AptGetWithRetries "$download_timeout" install --download-only "${packages[@]}"
  fi
  # Everything is in the local cache now: the actual install needs no network.
  AptGet "$install_timeout" install --no-download "${packages[@]}"
fi
