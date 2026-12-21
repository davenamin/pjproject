#!/bin/sh
# Installs the rp2040js emulator and the RP2040 boot ROM it runs
set -e
cd "$(dirname "$0")"
npm install --no-audit --no-fund
version=$(node -p "require('./node_modules/rp2040js/package.json').version")
curl -fsSL -o node_modules/rp2040-bootrom-b1.ts \
    "https://raw.githubusercontent.com/wokwi/rp2040js/v$version/demo/bootrom.ts"
