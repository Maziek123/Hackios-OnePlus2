#!/bin/bash
# stands in for ldid in System Check's build.sh: "ldid -S<entitlements> <binary>" -> an ad-hoc codesign with them
set -e
ent=${1#-S}
exec codesign -s - --force --entitlements "$ent" "$2"
