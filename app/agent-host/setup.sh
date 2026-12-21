#!/bin/sh
# Links the runtime into the host project. Run once per checkout. The links are not committed.
set -e
here=$(cd "$(dirname "$0")" && pwd)
plugin=$(cd "$here/../../KismetAI" && pwd)
link() { [ -e "$1" ] || ln -s "$2" "$1"; }
link "$here/Source/KismetAIRuntime" "$plugin/Source/KismetAIRuntime"
link "$here/Config" "$plugin/Config"
link "$here/Scripts" "$plugin/Scripts"
# A Program target does not load the plugin, so it cannot find Config on disk: compile it in.
printf '1\n' > "$here/.embed-config"
