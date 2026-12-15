#!/bin/sh
# Fake handler step -- all logic is in ../fake_impl.sh
exec /bin/sh "$(dirname "$0")/../fake_impl.sh" get_version "$@"
