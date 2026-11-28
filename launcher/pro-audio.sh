#!/bin/bash
# Toggle the optional Pro Audio engine in this B2B Studio Linux package.
#
# The package defaults to the standard WebAudio path: the engine binary
# is shipped disabled (app/resources/engine/b2b-engine.disabled), so the
# shell never starts it. Renaming it to "b2b-engine" enables the native
# engine. The app must be restarted for a change to take effect.
#
# Usage: ./pro-audio.sh [on|off|status]
set -u
cd "$(dirname "$0")"

ENGINE_DIR="app/resources/engine"
ENABLED="$ENGINE_DIR/b2b-engine"
DISABLED="$ENGINE_DIR/b2b-engine.disabled"

state() {
  if [ -e "$ENABLED" ]; then echo on
  elif [ -e "$DISABLED" ]; then echo off
  else echo missing; fi
}

case "${1:-status}" in
  on)
    case "$(state)" in
      on)  echo "Pro Audio engine is already ON." ;;
      off)
        mv "$DISABLED" "$ENABLED"
        echo "Pro Audio engine ON — the native engine will be used."
        echo "Restart B2B Studio for this to take effect."
        ;;
      missing)
        echo "Pro Audio engine is not installed in this package."
        echo "Rebuild with ./build.sh --pro-audio to include it."
        ;;
    esac
    ;;
  off)
    case "$(state)" in
      off) echo "Pro Audio engine is already OFF (WebAudio path)." ;;
      on)
        mv "$ENABLED" "$DISABLED"
        echo "Pro Audio engine OFF — back to the WebAudio path."
        echo "Restart B2B Studio for this to take effect."
        ;;
      missing)
        echo "Pro Audio engine is not installed in this package."
        echo "Rebuild with ./build.sh --pro-audio to include it."
        ;;
    esac
    ;;
  status)
    case "$(state)" in
      on)      echo "Pro Audio engine: ON (native engine, used from the next app start)" ;;
      off)     echo "Pro Audio engine: OFF (WebAudio path) — './pro-audio.sh on' enables it" ;;
      missing) echo "Pro Audio engine: not installed — rebuild with ./build.sh --pro-audio to include it" ;;
    esac
    ;;
  *)
    echo "usage: $0 [on|off|status]" >&2
    exit 2
    ;;
esac
