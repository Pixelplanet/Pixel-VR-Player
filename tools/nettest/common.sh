# Shared settings for the network test harness (sourced by the other scripts, never run itself).
# Everything lives under NT_DIR; nothing outside it is touched except one unix user and the
# processes the servers run as. Change a value by exporting it before calling a script.

NT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
NT_DIR="${NT_DIR:-/tmp/pvr-nettest}"

# Three loopback addresses (127.0.0.0/8 is all local on Linux), so a host name that leaks into a
# log can be told from the others. Samba only listens on the address of a real interface (127.0.0.1
# on lo), the other two servers take their own.
NT_SMB_HOST="${NT_SMB_HOST:-127.0.0.1}"
NT_SSH_HOST="${NT_SSH_HOST:-127.0.0.3}"
# (A second address of the same sshd: the player knows it by a different name, so the host-key
# check can be tried with a wrong key without touching the real one.)
NT_SSH_HOST2="${NT_SSH_HOST2:-127.0.0.5}"
NT_SSH_PORT="${NT_SSH_PORT:-2222}"
NT_DAV_HOST="${NT_DAV_HOST:-127.0.0.4}"
NT_DAV_PORT="${NT_DAV_PORT:-8080}"

# The test account: a real unix user (sshd and smbd map logins to one), made up for the test.
NT_USER="${NT_USER:-pvrtester}"
# (Awkward on purpose: a space, a colon, # % & quotes, a non-ASCII letter. Passwords like that travel
# through URLs, auth files and HTTP headers in the player.)
NT_PASS="${NT_PASS:-P@ss w0rd:#%20&\"é\'x}"

NT_BUILD="${NT_BUILD:-$NT_ROOT/build-pool}"

# smbd, sshd and apache are started as root (they switch to the test user per login).
if [[ $EUID -eq 0 ]]; then NT_SUDO=(); else NT_SUDO=(sudo -n); fi

nt_log() { printf '[nettest] %s\n' "$*"; }
nt_die() { printf '[nettest] ERROR: %s\n' "$*" >&2; exit 1; }
