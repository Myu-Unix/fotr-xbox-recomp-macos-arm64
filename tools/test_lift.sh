#!/bin/sh
# Lift the tested functions, compile them with runtime/ and tests/, run the tests: `make test` (see Makefile).
# Everything it builds goes under build/ (git-ignored: the lifted C is a translation of the game code).
set -e
cd "$(dirname "$0")/.."
exec make test "$@"
