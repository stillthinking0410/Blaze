#!/bin/bash
set -euo pipefail

directory="$(cd "$(dirname "$0")" && pwd)"
exec /usr/bin/perl "$directory/exiftool.pl" "$@"
