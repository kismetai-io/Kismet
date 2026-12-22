#!/bin/sh
# Builds the macOS app and its disk image: target/release/bundle/dmg/Kismet_<version>_<arch>.dmg
# Needs Rust, Node and Xcode, and the agent host built in Shipping (see the README).
# The app is not signed and not notarised.
#
# KISMET_WITHOUT_AGENT_HOST=1 builds an app without the agent host, for a Mac that cannot build it (an
# engine from the Epic launcher cannot). `kismet run` then needs KISMET_AGENT_HOST.
set -eu
app=$(cd "$(dirname "$0")/.." && pwd)
stage="$app/target/installer-files"
arch=$(rustc -vV | sed -n 's/^host: //p')
host="$app/agent-host/Binaries/Mac/KismetAgentHost-Mac-Shipping"
[ -f "$host" ] || host="$app/agent-host/Binaries/Mac/KismetAgentHost"

cd "$app"
# Without this the programs carry the path of this user's folder in their messages.
RUSTFLAGS="--remap-path-prefix=$HOME=~ --remap-path-prefix=$app=kismet"
export RUSTFLAGS
cargo build --release --locked

rm -rf "$stage"
mkdir -p "$stage"
cp "$app/../LICENSE" "$stage/LICENSE"
# The bundler takes a program named for its system, and puts it beside the app's own as `kismet`.
cp target/release/kismet "$stage/kismet-$arch"
programs='"../target/installer-files/kismet"'
if [ -f "$host" ]; then
    cp "$host" "$stage/KismetAgentHost-$arch"
    programs="$programs, \"../target/installer-files/KismetAgentHost\""
elif [ "${KISMET_WITHOUT_AGENT_HOST:-}" = 1 ]; then
    echo "NOTE: this app has no agent host. kismet run needs KISMET_AGENT_HOST."
else
    echo "The agent host is not built: $app/agent-host/Binaries/Mac has no KismetAgentHost." >&2
    echo "Build it (see the README), or set KISMET_WITHOUT_AGENT_HOST=1." >&2
    exit 1
fi
cat > "$stage/tauri.json" <<JSON
{ "bundle": { "externalBin": [$programs], "resources": { "../target/installer-files/LICENSE": "LICENSE" } } }
JSON

(cd desktop && npx --yes '@tauri-apps/cli@2.13.1' build --bundles app --config "$stage/tauri.json")

# The disk image is made here and not by the bundler, whose script arranges the window through Finder
# and needs the Automation permission for that.
version=$(sed -n 's/^ *"version": "\(.*\)",/\1/p' desktop/tauri.conf.json)
image="$app/target/release/bundle/dmg/Kismet_${version}_$(uname -m).dmg"
folder="$stage/dmg"
mkdir -p "$folder" "$(dirname "$image")"
cp -R "$app/target/release/bundle/macos/Kismet.app" "$folder/"
ln -s /Applications "$folder/Applications"
hdiutil create -volname Kismet -srcfolder "$folder" -ov -format UDZO "$image" > /dev/null
rm -rf "$folder"
ls -l "$image"
