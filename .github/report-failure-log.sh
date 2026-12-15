#!/bin/bash
# Turns the interesting part of failed CI step logs into GitHub error
# annotations, so a failure can be read from the run summary (and through
# the check-runs API) without downloading the full job log.
#
# usage: report-failure-log.sh <log directory>
# GitHub keeps at most 10 error annotations per step, so each log gets a
# short "matching lines" block and a "last lines" block.

dir="${1:-ci-logs}"
[ -d "$dir" ] || exit 0

emit() {
  # $1 title, stdin text -> one annotation (newlines encoded as %0A)
  local text
  text=$(sed -e 's/\r$//' -e 's/%/%25/g' | awk 'BEGIN{ORS="%0A"} {print}')
  [ -n "$text" ] && echo "::error title=$1::${text}"
}

# newest log first: the step that failed is normally the last one written
# shellcheck disable=SC2012  # our own log names, no spaces
for log in $(ls -t "$dir"/*.log 2>/dev/null | head -n 2); do
  name=$(basename "$log")
  grep -n -i -E '(^|[^a-z_])(errors?|fatal|undefined reference|cannot find|could not|not found|no such file)([^a-z_]|$)|failed' "$log" \
    | grep -v -i -E 'warning|-Werror|error_code|errors? *= *0' \
    | cut -c1-300 | tail -n 40 | emit "$name: error lines"
  tail -n 40 "$log" | cut -c1-300 | emit "$name: last lines"
done

df -h 2>/dev/null | emit "disk usage"
exit 0
