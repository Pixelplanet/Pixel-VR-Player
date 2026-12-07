#!/usr/bin/env bash
# Installs what the harness needs on top of tools/pool/setup.sh (Debian / Ubuntu): the three
# servers, smbclient (the player's SMB downloads run it), ffmpeg (makes the test videos).
# Idempotent: nothing happens when everything is there.
set -euo pipefail
source "$(dirname "$0")/common.sh"

command -v apt-get >/dev/null || nt_die "apt-based distro required (install samba, openssh-server, apache2, smbclient, ffmpeg yourself)"
pkgs=(samba samba-common-bin smbclient openssh-server openssh-client apache2 apache2-utils ffmpeg)
missing=()
for p in "${pkgs[@]}"; do
  dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q "install ok installed" || missing+=("$p")
done
if ((${#missing[@]} == 0)); then
  nt_log "setup: all server packages already installed"
  exit 0
fi
nt_log "setup: installing ${missing[*]}"
"${NT_SUDO[@]}" apt-get update
"${NT_SUDO[@]}" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "${missing[@]}"
# The packages start their own system services where there is an init system: stop and disable
# them, the harness runs private instances on other addresses.
for svc in smbd nmbd samba-ad-dc ssh apache2; do
  if command -v systemctl >/dev/null && systemctl is-active --quiet "$svc" 2>/dev/null; then
    "${NT_SUDO[@]}" systemctl disable --now "$svc" >/dev/null 2>&1 || true
  fi
done
nt_log "setup: done"
