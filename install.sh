#!/bin/sh
# Install vrelay as a systemd service.
# usage: sudo ./install.sh NODE_NAME https://your-worker.workers.dev [extra vrelay options]
set -e
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
[ $# -ge 2 ] || { echo "usage: $0 NODE_NAME WORKER_URL [options]"; exit 1; }
chmod +x ./vrelay 2>/dev/null || true
[ -x ./vrelay ] || { echo "./vrelay not found or not executable"; exit 1; }
name=$1; url=$2; shift 2

printf "Mesh secret (same on every VPS): "
stty -echo 2>/dev/null || true
read -r secret
stty echo 2>/dev/null || true
echo
[ ${#secret} -ge 32 ] || { echo "secret too short"; exit 1; }

install -m 755 vrelay /usr/local/bin/vrelay
umask 077
cat > /etc/vrelay.env <<EOF
VRELAY_SECRET=$secret
VRELAY_ARGS="--name $name --worker $url $*"
EOF
umask 022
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
systemctl daemon-reload
systemctl enable vrelay
systemctl restart vrelay
echo "done. logs: journalctl -u vrelay -f"
