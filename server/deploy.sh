#!/bin/sh
# One command to put a PortableKart lobby node on a Linux server you can ssh into as root (or a
# sudoer): copies pknode.py, makes a pknode user, installs a systemd service on UDP 31415 and opens
# the port in ufw/firewalld if one is active. Run again to update; the ratings database stays.
#
#   server/deploy.sh root@your.server        (or user@host with sudo)
set -eu
[ $# -ge 1 ] || { echo "usage: $0 user@host [port]"; exit 1; }
HOST=$1
PORT=${2:-31415}
DIR=$(cd "$(dirname "$0")" && pwd)
scp "$DIR/pknode.py" "$DIR/pknode.service" "$HOST:/tmp/"
ssh "$HOST" "PORT=$PORT sh -s" <<'REMOTE'
set -eu
SUDO=; [ "$(id -u)" = 0 ] || SUDO=sudo
command -v python3 >/dev/null || { $SUDO apt-get update && $SUDO apt-get install -y python3 || $SUDO dnf install -y python3; }
id pknode >/dev/null 2>&1 || $SUDO useradd --system --home /var/lib/pknode --shell /usr/sbin/nologin pknode
$SUDO mkdir -p /opt/pknode /var/lib/pknode
$SUDO install -m 644 /tmp/pknode.py /opt/pknode/pknode.py
sed "s/--port 31415/--port $PORT/" /tmp/pknode.service | $SUDO tee /etc/systemd/system/pknode.service >/dev/null
$SUDO chown pknode: /var/lib/pknode
$SUDO systemctl daemon-reload
$SUDO systemctl enable --now pknode
$SUDO systemctl restart pknode
if command -v ufw >/dev/null && $SUDO ufw status | grep -q active; then $SUDO ufw allow "$PORT/udp"; fi
if command -v firewall-cmd >/dev/null && $SUDO firewall-cmd --state >/dev/null 2>&1; then
  $SUDO firewall-cmd --permanent --add-port="$PORT/udp" && $SUDO firewall-cmd --reload
fi
sleep 1
$SUDO systemctl --no-pager --lines=3 status pknode
REMOTE
echo "node up on $HOST udp $PORT. In the game: pk_net.txt next to the EBOOT, line node=${HOST#*@}:$PORT"
