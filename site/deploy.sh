#!/bin/bash
# Deploy the Kairn website to its host (~/kairn-site, systemd user unit kairn-site on :4390), which a reverse proxy
# serves at https://buzzcloud.win/kairn/ with the /kairn prefix stripped (server/Caddyfile.snippet).
# The host and SSH key come from site/deploy.env (not in git; copy deploy.env.example).
# Usage: site/deploy.sh            (copies site/landing/index.html and site/landing/brand/ to public/)
set -euo pipefail
cd "$(dirname "$0")"
[ -f deploy.env ] || { echo "site/deploy.env is missing: copy site/deploy.env.example and fill it in" >&2; exit 1; }
. ./deploy.env
HOST="$SITE_HOST"
SSH=(ssh -o BatchMode=yes -i "$SITE_KEY")
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/public"
cp server/server.js server/kairn-site.service "$STAGE/"
if [ -f landing/index.html ]; then
  cp landing/index.html "$STAGE/public/"
  [ -d landing/brand ] && cp -R landing/brand "$STAGE/public/brand"
  [ -f landing/brand/favicon.svg ] && cp landing/brand/favicon.svg "$STAGE/public/favicon.svg"
else
  echo "<!doctype html><title>Kairn</title><p>Kairn: coming soon." > "$STAGE/public/index.html"
fi
COPYFILE_DISABLE=1 tar --no-xattrs -czf - -C "$STAGE" . | "${SSH[@]}" "$HOST" 'mkdir -p ~/kairn-site && rm -rf ~/kairn-site/public && tar -xzf - -C ~/kairn-site'
"${SSH[@]}" "$HOST" 'mkdir -p ~/.config/systemd/user && cp ~/kairn-site/kairn-site.service ~/.config/systemd/user/ &&
  systemctl --user daemon-reload && systemctl --user enable -q kairn-site && systemctl --user restart kairn-site &&
  sleep 1 && systemctl --user is-active kairn-site && ~/.local/opt/node/bin/node -e "fetch(\"http://127.0.0.1:4390/\").then(async r => console.log(\"local check: HTTP\", r.status, (await r.text()).length, \"bytes\"))"'
