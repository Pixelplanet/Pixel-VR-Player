#!/usr/bin/env bash
# Private Samba, OpenSSH and Apache (mod_dav) servers on loopback addresses, for the network tests.
#   servers.sh start     write the configs, create the test user, start all three (idempotent)
#   servers.sh stop      stop them (files under $NT_DIR stay)
#   servers.sh status    one line per server; exit 0 when all three answer
#   servers.sh clean     stop, delete $NT_DIR and the test user
# Needs root for the servers themselves (smbd, sshd and apache switch to the test user per login):
# run as root, or as a user with passwordless sudo. Nothing under /etc is read or changed.
set -euo pipefail
source "$(dirname "$0")/common.sh"

CONF="$NT_DIR/conf"; LOGS="$NT_DIR/logs"; RUN="$NT_DIR/run"; DATA="$NT_DIR/data"
SMB_PORT=445

port_open() { (exec 3<>"/dev/tcp/$1/$2") 2>/dev/null; }
pid_alive() { [[ -s "$1" ]] && "${NT_SUDO[@]}" kill -0 "$(cat "$1")" 2>/dev/null; }

# A shell that refuses a login. (sshd also wants the file to exist: nologin is missing on some images.)
no_shell() {
  local f
  for f in /usr/sbin/nologin /sbin/nologin /bin/false /usr/bin/false; do [[ -x "$f" ]] && { echo "$f"; return; }; done
  echo /bin/false
}

make_user() {
  if ! id "$NT_USER" >/dev/null 2>&1; then
    nt_log "creating unix user $NT_USER (no home, no shell: it can only do SFTP and SMB)"
    "${NT_SUDO[@]}" useradd --system --no-create-home --home-dir /nonexistent --shell "$(no_shell)" "$NT_USER"
  fi
  # (Also for an account an older version of this script made with a shell.)
  "${NT_SUDO[@]}" usermod --shell "$(no_shell)" "$NT_USER" 2>/dev/null || true
  # A password for sshd (PAM). --system users have none until this is run; `stop` locks it again
  # (the password is public: the account must not be usable while no test runs).
  echo "$NT_USER:$NT_PASS" | "${NT_SUDO[@]}" chpasswd
}

# Extra Samba instances for the symlink research (README, "Symlinks over SMB"): the same tree
# ($DATA/smb-links, made by make_tree.sh) served with different server settings, each by its own smbd
# on its own port (smb://127.0.0.1:PORT/share). Name:port:global settings. All share names are the same:
#   <variant>-links (follow symlinks = yes, Samba's default), <variant>-nofollow (follow symlinks = no),
#   <variant>-wide (wide links = yes; needs "allow insecure wide links" in the global part to work).
LINK_VARIANTS=(
  "default:445:"
  "unix3:4451:smb3 unix extensions = yes"
  "wide:4452:allow insecure wide links = yes"
  "unix3wide:4454:smb3 unix extensions = yes; allow insecure wide links = yes"
  "smb1:4453:server min protocol = NT1; server max protocol = NT1; smb1 unix extensions = yes"
)

write_link_variants() {
  local v name port glob d
  for v in "${LINK_VARIANTS[@]}"; do
    IFS=: read -r name port glob <<<"$v"
    d="$NT_DIR/samba-$name"
    mkdir -p "$d"/{private,lock,state,cache,pid,ncalrpc}
    local share_blocks
    share_blocks="
[$name-links]
   path = $DATA/smb-links
   guest ok = yes
   read only = no

[$name-nofollow]
   path = $DATA/smb-links
   guest ok = yes
   read only = no
   follow symlinks = no

[$name-wide]
   path = $DATA/smb-links
   guest ok = yes
   read only = no
   wide links = yes

# The delete lab (make_tree.sh): a fresh copy of the link folder per share, deleted by net_test.
[$name-dl-links]
   path = $DATA/smb-dellab/$name-links
   guest ok = yes
   read only = no

[$name-dl-nofollow]
   path = $DATA/smb-dellab/$name-nofollow
   guest ok = yes
   read only = no
   follow symlinks = no

[$name-dl-wide]
   path = $DATA/smb-dellab/$name-wide
   guest ok = yes
   read only = no
   wide links = yes
"
    if [[ "$name" == default ]]; then
      LINK_SHARES_MAIN="$share_blocks
[reparse]
   path = $DATA/smb-reparse
   guest ok = yes
   read only = no
   store dos attributes = yes

# Hidden files decided by the server (make_tree.sh, \"smb-dots\"): the same folder with Samba's
# default (hide dot files = yes: dot-files get the DOS hidden attribute) and with dot-files shown.
# Both hide \"hidden by name*\" (hide files) and honour a stored hidden attribute (user.DOSATTRIB).
[dots-hidden]
   path = $DATA/smb-dots
   guest ok = yes
   read only = yes
   hide dot files = yes
   hide files = /hidden by name*/
   store dos attributes = yes

[dots-shown]
   path = $DATA/smb-dots
   guest ok = yes
   read only = yes
   hide dot files = no
   hide files = /hidden by name*/
   store dos attributes = yes

# Cancel while a delete checks a folder (reached through a slow TCP relay in net_test).
[cancel-lab]
   path = $DATA/smb-cancel
   guest ok = yes
   read only = no
"   # (appended to the main smb.conf)
      continue
    fi
    cat > "$CONF/smb-$name.conf" <<CFG
[global]
   workgroup = WORKGROUP
   netbios name = PVRLINK$(echo "$name" | tr a-z A-Z | cut -c1-6)
   server min protocol = SMB2
   server max protocol = SMB3
   interfaces = lo
   bind interfaces only = yes
   smb ports = $port
   disable netbios = yes
   security = user
   map to guest = Bad User
   guest account = $NT_USER
   passdb backend = tdbsam:$d/private/passdb.tdb
   private dir = $d/private
   lock directory = $d/lock
   state directory = $d/state
   cache directory = $d/cache
   pid directory = $d/pid
   ncalrpc dir = $d/ncalrpc
   log file = $LOGS/smbd-$name.log
   max log size = 0
   log level = 1
   load printers = no
   printing = bsd
   printcap name = /dev/null
   disable spoolss = yes
   usershare max shares = 0
$(IFS=';'; for g in $glob; do printf '   %s\n' "${g# }"; done)
$share_blocks
CFG
  done
}

write_configs() {
  mkdir -p "$CONF" "$LOGS" "$RUN" "$NT_DIR/ssh" "$NT_DIR/samba/private" "$NT_DIR/samba/lock" \
           "$NT_DIR/samba/state" "$NT_DIR/samba/cache" "$NT_DIR/samba/pid" "$NT_DIR/samba/ncalrpc" "$NT_DIR/apache" "$DATA"
  chmod 755 "$NT_DIR" "$CONF" "$LOGS" "$RUN" "$DATA"

  cat > "$CONF/smb.conf" <<CFG
[global]
   workgroup = WORKGROUP
   netbios name = PVRNETTEST
   server string = Pixel VR Player network test
   server min protocol = SMB2
   server max protocol = SMB3
   interfaces = lo
   bind interfaces only = yes
   smb ports = $SMB_PORT
   disable netbios = yes
   security = user
   map to guest = Bad User
   guest account = $NT_USER
   passdb backend = tdbsam:$NT_DIR/samba/private/passdb.tdb
   private dir = $NT_DIR/samba/private
   lock directory = $NT_DIR/samba/lock
   state directory = $NT_DIR/samba/state
   cache directory = $NT_DIR/samba/cache
   pid directory = $NT_DIR/samba/pid
   ncalrpc dir = $NT_DIR/samba/ncalrpc
   log file = $LOGS/smbd.log
   max log size = 0
   log level = 1 auth_audit:3
   load printers = no
   printing = bsd
   printcap name = /dev/null
   disable spoolss = yes
   usershare max shares = 0

[guest]
   path = $DATA/smb-guest
   guest ok = yes
   read only = no

[secure]
   path = $DATA/smb-secure
   valid users = $NT_USER
   guest ok = no
   read only = no

[locked]
   path = $DATA/smb-locked
   guest ok = yes
   read only = yes

[Filme & Mehr ü]
   path = $DATA/smb-odd
   guest ok = yes
   read only = no

# Names as they are on disk (no 8.3 short names): a server that lists a name with a line break.
[hostile]
   path = $DATA/smb-hostile
   guest ok = yes
   read only = yes
   mangled names = no
CFG

  write_link_variants
  printf '%s\n' "$LINK_SHARES_MAIN" >> "$CONF/smb.conf"

  [[ -f "$NT_DIR/ssh/ssh_host_ed25519_key" ]] || ssh-keygen -q -t ed25519 -N '' -f "$NT_DIR/ssh/ssh_host_ed25519_key"
  cat > "$CONF/sshd_config" <<CFG
Port $NT_SSH_PORT
ListenAddress $NT_SSH_HOST
ListenAddress $NT_SSH_HOST2
HostKey $NT_DIR/ssh/ssh_host_ed25519_key
PidFile $RUN/sshd.pid
PasswordAuthentication yes
KbdInteractiveAuthentication no
PubkeyAuthentication no
UsePAM yes
AllowUsers $NT_USER
StrictModes no
LogLevel VERBOSE
Subsystem sftp internal-sftp
# The account has a fixed, public password: SFTP only, no shell, no tunnels.
ForceCommand internal-sftp
PermitTTY no
AllowTcpForwarding no
X11Forwarding no
CFG

  htpasswd -bc "$CONF/htpasswd" "$NT_USER" "$NT_PASS" >/dev/null 2>&1
  chmod 644 "$CONF/htpasswd"
  # Modules the build has compiled in cannot be loaded (Debian builds differ); load the rest.
  local mods=/usr/lib/apache2/modules builtin
  builtin="$(apache2 -l)"
  load_modules() {
    local m
    for m in mpm_event authn_core authz_core authn_file authz_user auth_basic mime dir alias dav dav_fs; do
      grep -q "mod_$m.c" <<<"$builtin" || echo "LoadModule ${m}_module $mods/mod_$m.so"
    done
  }
  cat > "$CONF/apache.conf" <<CFG
ServerRoot "$NT_DIR/apache"
ServerName localhost
Listen $NT_DAV_HOST:$NT_DAV_PORT
PidFile "$RUN/apache.pid"
User $NT_USER
Group $NT_USER
ErrorLog "$LOGS/apache-error.log"
LogLevel warn
LogFormat "%h %u %>s %m %U" nettest
CustomLog "$LOGS/apache-access.log" nettest
DAVLockDB "$NT_DIR/apache/davlock"
Mutex "file:$NT_DIR/apache" default
$(load_modules)
TypesConfig /etc/mime.types
DocumentRoot "$DATA/dav"
<Directory "$DATA/dav">
    Dav On
    Options +FollowSymLinks
    AllowOverride None
    AuthType Basic
    AuthName "Pixel VR Player test"
    AuthUserFile "$CONF/htpasswd"
    Require valid-user
</Directory>
CFG
  "${NT_SUDO[@]}" chown "$NT_USER:$NT_USER" "$NT_DIR/apache"

  # What the test program reads (key=value; see tools/nettest/net_test.cpp).
  cat > "$CONF/nettest.conf" <<CFG
dir=$NT_DIR
smb_host=$NT_SMB_HOST
ssh_host=$NT_SSH_HOST
ssh_host2=$NT_SSH_HOST2
ssh_port=$NT_SSH_PORT
dav_host=$NT_DAV_HOST
dav_port=$NT_DAV_PORT
user=$NT_USER
pass=$NT_PASS
smb_log=$LOGS/smbd.log
ssh_log=$LOGS/sshd.log
dav_log=$LOGS/apache-access.log
CFG
}

start_all() {
  command -v smbd >/dev/null && command -v sshd >/dev/null && command -v apache2 >/dev/null ||
    nt_die "samba, openssh-server or apache2 missing: run tools/nettest/setup.sh"
  "${NT_SUDO[@]}" true || nt_die "root (or passwordless sudo) is needed to start the servers"
  make_user
  write_configs
  # The data directories must exist before the servers read their configs.
  for d in smb-guest smb-secure smb-locked smb-odd smb-hostile smb-links smb-reparse smb-dots smb-cancel sftp dav; do mkdir -p "$DATA/$d"; done

  # (The Samba password is set every time, also when smbd runs already: a changed NT_PASS applies live.)
  printf '%s\n%s\n' "$NT_PASS" "$NT_PASS" | "${NT_SUDO[@]}" smbpasswd -c "$CONF/smb.conf" -a -s "$NT_USER" >/dev/null
  if ! pid_alive "$NT_DIR/samba/pid/smbd.pid" || ! port_open "$NT_SMB_HOST" "$SMB_PORT"; then
    "${NT_SUDO[@]}" rm -f "$LOGS/smbd.log"
    "${NT_SUDO[@]}" smbd -D -s "$CONF/smb.conf"
  fi
  local v vn vp vg
  for v in "${LINK_VARIANTS[@]}"; do
    IFS=: read -r vn vp vg <<<"$v"
    [[ "$vn" == default ]] && continue
    if ! pid_alive "$NT_DIR/samba-$vn/pid/smbd.pid" || ! port_open "$NT_SMB_HOST" "$vp"; then
      "${NT_SUDO[@]}" rm -f "$LOGS/smbd-$vn.log"
      "${NT_SUDO[@]}" smbd -D -s "$CONF/smb-$vn.conf"
    fi
  done
  if ! pid_alive "$RUN/sshd.pid" || ! port_open "$NT_SSH_HOST" "$NT_SSH_PORT"; then
    "${NT_SUDO[@]}" mkdir -p /run/sshd
    "${NT_SUDO[@]}" rm -f "$LOGS/sshd.log"
    "${NT_SUDO[@]}" /usr/sbin/sshd -f "$CONF/sshd_config" -E "$LOGS/sshd.log"
  fi
  if ! pid_alive "$RUN/apache.pid" || ! port_open "$NT_DAV_HOST" "$NT_DAV_PORT"; then
    "${NT_SUDO[@]}" rm -f "$LOGS/apache-access.log" "$LOGS/apache-error.log"
    "${NT_SUDO[@]}" apache2 -f "$CONF/apache.conf" -k start
  fi
  local i
  for i in $(seq 1 50); do
    if port_open "$NT_SMB_HOST" "$SMB_PORT" && port_open "$NT_SSH_HOST" "$NT_SSH_PORT" && port_open "$NT_DAV_HOST" "$NT_DAV_PORT"; then
      "${NT_SUDO[@]}" chmod -R a+rX "$LOGS" 2>/dev/null || true
      status_all
      return 0
    fi
    sleep 0.3
  done
  status_all || true
  nt_die "a server did not come up (logs in $LOGS)"
}

status_all() {
  local rc=0
  for entry in "Samba (SMB2/3)|$NT_SMB_HOST|$SMB_PORT" "OpenSSH (SFTP)|$NT_SSH_HOST|$NT_SSH_PORT" "Apache mod_dav (WebDAV)|$NT_DAV_HOST|$NT_DAV_PORT"; do
    IFS='|' read -r name host port <<<"$entry"
    if port_open "$host" "$port"; then nt_log "up    $name on $host:$port"
    else nt_log "DOWN  $name on $host:$port"; rc=1; fi
  done
  return $rc
}

stop_all() {
  if [[ -f "$RUN/apache.pid" ]]; then "${NT_SUDO[@]}" apache2 -f "$CONF/apache.conf" -k stop 2>/dev/null || true; fi
  for pf in "$RUN/sshd.pid" "$NT_DIR/samba/pid/smbd.pid" "$NT_DIR"/samba-*/pid/smbd.pid; do
    if pid_alive "$pf"; then "${NT_SUDO[@]}" kill "$(cat "$pf")" 2>/dev/null || true; fi
  done
  # smbd forks a child per connection and ends them with the parent; give it a moment.
  local i
  for i in $(seq 1 30); do
    port_open "$NT_SMB_HOST" "$SMB_PORT" || port_open "$NT_SSH_HOST" "$NT_SSH_PORT" || port_open "$NT_DAV_HOST" "$NT_DAV_PORT" || break
    sleep 0.2
  done
  # The password is in the repository: lock the account until the next start.
  if id "$NT_USER" >/dev/null 2>&1; then "${NT_SUDO[@]}" passwd -l "$NT_USER" >/dev/null 2>&1 || true; fi
  nt_log "servers stopped"
}

case "${1:-}" in
  start) start_all ;;
  stop) stop_all ;;
  status) status_all ;;
  clean)
    stop_all
    "${NT_SUDO[@]}" rm -rf "$NT_DIR"
    if id "$NT_USER" >/dev/null 2>&1; then "${NT_SUDO[@]}" userdel "$NT_USER" 2>/dev/null || true; fi
    nt_log "removed $NT_DIR and user $NT_USER"
    ;;
  *) echo "usage: servers.sh start|stop|status|clean" >&2; exit 2 ;;
esac
