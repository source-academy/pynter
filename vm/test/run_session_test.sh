#!/bin/bash

set -o pipefail

runner="$1"
dir="$2"

"$runner" "$dir"/{1,2,3,4,5,4b,6,7}.pvm | diff -u "$dir/session.out" -
