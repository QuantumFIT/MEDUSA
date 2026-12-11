#!/usr/bin/env bash
# Installs the given Debian packages on a GitHub-hosted Ubuntu runner,
# retrying `apt-get update` and `apt-get install` together.
#
# Usage: bash .github/scripts/apt-install.sh PACKAGE...
#
# Why both together: on some runner images `apt-get update` now and then
# succeeds after fetching only part of the package lists (the Microsoft
# repository, not Ubuntu's), and the install then fails with "Unable to
# locate package cmake". Retrying the install alone would reuse the same
# incomplete lists, and `Acquire::Retries` does not help as nothing failed
# to download. Each attempt therefore starts from a fresh update.
set -euo pipefail

if [ "$#" -eq 0 ]; then
    echo "usage: $0 PACKAGE..." >&2
    exit 2
fi

attempts=3
for i in $(seq 1 "${attempts}"); do
    if sudo apt-get update -o Acquire::Retries=3 &&
       sudo apt-get install -y --no-install-recommends "$@"; then
        exit 0
    fi
    if [ "${i}" -lt "${attempts}" ]; then
        echo "::warning::apt-get failed (attempt ${i} of ${attempts}); retrying in $((i * 20)) s"
        sleep $((i * 20))
    fi
done
echo "::error::apt-get failed ${attempts} times: $*"
exit 1
