#!/bin/sh
set -eu
if [ "$(id -u)" -ne 0 ]; then
    printf '%s\n' 'Run this installer as root.' >&2
    exit 1
fi
cd "$(dirname "$0")"
if ss -ltnH 'sport = :9494' | grep -q . && ! systemctl is-active --quiet ls-ktool-relay.service; then
    printf '%s\n' 'Port 9494 is already occupied; the existing service was not changed.' >&2
    exit 1
fi
if ! python3 -m venv --help >/dev/null 2>&1 || ! dpkg-query -W -f='${Status}' python3-venv 2>/dev/null | grep -q 'install ok installed'; then
    apt-get update
    DEBIAN_FRONTEND=noninteractive apt-get install -y python3-venv
fi
if ! id ls-relay >/dev/null 2>&1; then
    useradd --system --no-create-home --shell /usr/sbin/nologin ls-relay
fi
install -d -m 755 /opt/ls-ktool-relay
install -m 644 relay.py requirements.txt /opt/ls-ktool-relay/
python3 -m venv /opt/ls-ktool-relay/venv
/opt/ls-ktool-relay/venv/bin/python -m pip install --disable-pip-version-check -r /opt/ls-ktool-relay/requirements.txt
install -m 644 ls-ktool-relay.service /etc/systemd/system/ls-ktool-relay.service
systemd-analyze verify /etc/systemd/system/ls-ktool-relay.service
systemctl daemon-reload
systemctl enable ls-ktool-relay.service
systemctl restart ls-ktool-relay.service
systemctl is-active ls-ktool-relay.service
printf '%s\n' 'HTTP relay listens on port 9494. Keep the existing firewall; allow TCP 9494 if needed.'