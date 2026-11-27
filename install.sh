#!/bin/sh
# Install vrelay as a systemd service with automatic GitHub updates.
# usage: sudo ./install.sh NODE_NAME [options]
set -e
cd "$(dirname "$0")"

[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
[ $# -ge 1 ] || { echo "usage: $0 NODE_NAME [options]"; exit 1; }

chmod +x ./vrelay 2>/dev/null || true
[ -x ./vrelay ] || { echo "./vrelay not found or not executable"; exit 1; }

name=$1; shift
DEFAULT_WORKER="https://vrelay-signal.ziggyapp.com.lk"

# Backwards compatibility: check if next arg is custom worker URL
worker_url="$DEFAULT_WORKER"
if [ $# -ge 1 ] && (echo "$1" | grep -q '^http'); then
    worker_url="$1"
    shift
fi

printf "Mesh secret (same on every VPS): "
stty -echo 2>/dev/null || true
read -r secret
stty echo 2>/dev/null || true
echo
[ ${#secret} -ge 32 ] || { echo "secret too short (must be at least 32 chars)"; exit 1; }

# Install main binary
install -m 755 vrelay /usr/local/bin/vrelay

# Environment config
umask 077
cat > /etc/vrelay.env <<EOF
VRELAY_SECRET=$secret
VRELAY_ARGS="--name $name --worker $worker_url $*"
EOF
umask 022

# Systemd main service
cat > /etc/systemd/system/vrelay.service <<'EOF'
[Unit]
Description=vrelay mesh node
After=network-online.target
Wants=network-online.target

[Service]
EnvironmentFile=/etc/vrelay.env
ExecStart=/usr/local/bin/vrelay run $VRELAY_ARGS
Restart=always
RestartSec=3
DynamicUser=yes
AmbientCapabilities=CAP_NET_BIND_SERVICE
NoNewPrivileges=yes
LimitNOFILE=65535
TasksMax=8192

[Install]
WantedBy=multi-user.target
EOF

# Install auto-updater script
cat > /usr/local/bin/vrelay-update <<'EOF'
#!/bin/sh
# vrelay auto-updater from GitHub public release/repo
set -e
REPO="OminduDissanayaka/vrelay"
TARGET="/usr/local/bin/vrelay"
TMP="/tmp/vrelay.download.$$"

cleanup() { rm -f "$TMP"; }
trap cleanup EXIT INT TERM

# Try downloading from raw GitHub main branch, or from releases/latest
URL_RAW="https://raw.githubusercontent.com/$REPO/main/vrelay"
URL_REL="https://github.com/$REPO/releases/latest/download/vrelay"

if ! curl -fsSL --connect-timeout 10 --max-time 120 "$URL_RAW" -o "$TMP" 2>/dev/null; then
    curl -fsSL --connect-timeout 10 --max-time 120 "$URL_REL" -o "$TMP" 2>/dev/null || exit 0
fi

# Ensure downloaded file is valid ELF binary
[ -s "$TMP" ] || exit 0
head_magic=$(head -c 4 "$TMP" 2>/dev/null || true)
if [ "$head_magic" != "$(printf '\177ELF')" ]; then
    exit 0
fi

chmod +x "$TMP"

OLD_HASH=""
[ -f "$TARGET" ] && OLD_HASH=$(sha256sum "$TARGET" 2>/dev/null | awk '{print $1}')
NEW_HASH=$(sha256sum "$TMP" 2>/dev/null | awk '{print $1}')

if [ -n "$NEW_HASH" ] && [ "$OLD_HASH" != "$NEW_HASH" ]; then
    logger -t vrelay-updater "New vrelay version found ($NEW_HASH). Updating..."
    install -m 755 "$TMP" "$TARGET"
    systemctl restart vrelay
    logger -t vrelay-updater "vrelay updated and restarted successfully."
fi
EOF

chmod 755 /usr/local/bin/vrelay-update

# Systemd auto-updater service & timer
cat > /etc/systemd/system/vrelay-update.service <<'EOF'
[Unit]
Description=vrelay automatic update check
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
ExecStart=/usr/local/bin/vrelay-update
EOF

cat > /etc/systemd/system/vrelay-update.timer <<'EOF'
[Unit]
Description=Periodic auto-updater for vrelay
After=network-online.target

[Timer]
OnBootSec=2min
OnUnitActiveSec=15min
Persistent=true

[Install]
WantedBy=timers.target
EOF

systemctl daemon-reload
systemctl enable --now vrelay
systemctl enable --now vrelay-update.timer

echo "done. vrelay is running!"
echo "auto-update timer is active (checks every 15 min)."
echo "logs: journalctl -u vrelay -f"
