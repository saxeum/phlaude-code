#!/usr/bin/env bash
# Regression test of the `herdr` API tool surface (CLI backend, protocol 22).
# Exercises read-only inspection, JSON shape, error paths, and a full
# create/mutate/close lifecycle in a throwaway workspace. Cleans up after
# itself. Usage: herdr_regress.sh
set -u
PASS=0; FAIL=0
ok(){ PASS=$((PASS+1)); printf '  ok   %s\n' "$1"; }
no(){ FAIL=$((FAIL+1)); printf '  FAIL %s -- %s\n' "$1" "${2:-}"; }

# assert a command exits 0 and emits parseable JSON with an id
json_ok(){ local label="$1"; shift
  local out; out="$("$@" 2>&1)"; local rc=$?
  if [ $rc -ne 0 ]; then no "$label" "rc=$rc: ${out:0:120}"; return 1; fi
  printf '%s' "$out" | jq -e 'has("id")' >/dev/null 2>&1 \
    && ok "$label" || no "$label" "not JSON w/ id: ${out:0:120}"
}

echo "== environment"
HVER=$(herdr --version | awk '{print $2}')
ok "version reported: $HVER"
st=$(herdr status 2>&1)
grep -q 'status: running' <<<"$st" && ok "server running" || no "server running" ""
grep -q 'endpoint_compatible: yes' <<<"$st" && ok "server endpoint_compatible" || no "endpoint_compatible" ""

echo "== schema"
hs=$(herdr api schema --json 2>&1)
printf '%s' "$hs" | jq -e '.protocol==22' >/dev/null && ok "schema protocol 22" || no "schema protocol" "mismatch"
printf '%s' "$hs" | jq -e '.schemas.request' >/dev/null && ok "schema has request" || no "schema request" "missing"
herdr api schema --output /tmp/h_schema_out.json >/dev/null 2>&1
[ -s /tmp/h_schema_out.json ] && ok "schema --output writes file" || no "schema --output" "empty"
rm -f /tmp/h_schema_out.json

echo "== snapshot"
snap=$(herdr api snapshot 2>&1)
printf '%s' "$snap" | jq -e '.result.snapshot.protocol==22' >/dev/null && ok "snapshot protocol 22" || no "snapshot protocol" "mismatch"
WS=$(printf '%s' "$snap" | jq -r '.result.snapshot.focused_workspace_id')
[ -n "$WS" ] && [ "$WS" != null ] && ok "snapshot focused workspace: $WS" || no "snapshot focused ws" "empty"

echo "== read-only list/get"
json_ok "workspace list" herdr workspace list
json_ok "tab list" herdr tab list
json_ok "pane list" herdr pane list
json_ok "agent list" herdr agent list
json_ok "worktree list" herdr worktree list
# list field sanity on the focused workspace
tw=$(herdr tab list --workspace "$WS" | jq -r '.result.tabs[0].tab_id')
json_ok "tab get $tw" herdr tab get "$tw"
jw=$(herdr workspace get "$WS" | jq -r '.result.workspace.workspace_id')
[ "$jw" = "$WS" ] && ok "workspace get roundtrip" || no "workspace get" "got $jw"

echo "== pane read-only surface"
MY="$HERDR_PANE_ID"
json_ok "pane current --current" herdr pane current --current
self=$(herdr pane current --current | jq -r '.result.pane.pane_id')
[ "$self" = "$MY" ] && ok "pane current --current == caller pane" || no "pane current" "got $self want $MY"
json_ok "pane get self" herdr pane get "$MY"
json_ok "pane layout" herdr pane layout --pane "$MY"
json_ok "pane process-info" herdr pane process-info --pane "$MY"
json_ok "pane edges" herdr pane edges --pane "$MY"
json_ok "pane neighbor" herdr pane neighbor --direction right --pane "$MY"
for src in visible recent recent-unwrapped; do
  o=$(herdr pane read "$MY" --source "$src" --lines 3 2>&1)
  [ -n "$o" ] && ok "pane read --source $src" || no "pane read $src" "empty"
done
ansi=$(herdr pane read "$MY" --lines 2 --format ansi 2>&1 | cat -v)
grep -q '\^\[\[' <<<"$ansi" && ok "pane read --format ansi emits escapes" || no "read ansi" "no escapes"

echo "== misc commands"
herdr session list --json | jq -e '.sessions|length>0' >/dev/null 2>&1 && ok "session list --json parses" || no "session list --json" "not parseable"
json_ok "notification show" herdr notification show regress --body t --sound none
# agent targeting: by pane works, unique-name resolution on the live set
ap=$(herdr agent list | jq -r '.result.agents[0].pane_id')
if [ -n "$ap" ]; then
  json_ok "agent get by pane ($ap)" herdr agent get "$ap"
  ar=$(herdr agent read "$ap" --source recent --lines 2 2>&1); [ -n "$ar" ] && ok "agent read by pane (text)" || no "agent read" "empty"
fi
# name fragility: two live agents share a name -> by-name lookup must NOT
# resolve to a wrong pane silently. Either it works (unique) or errors.
nm=$(herdr agent list | jq -r '.result.agents[0].agent')
cnt=$(herdr agent list | jq -r --arg n "$nm" '[.result.agents[]|select(.agent==$n)]|length')
herdr agent get "$nm" >/tmp/nb 2>&1; rcn=$?
if [ "$cnt" -gt 1 ]; then
  grep -q '"error"' /tmp/nb && ok "ambiguous agent name $nm rejected (cnt=$cnt)" || no "ambiguous name" "resolved anyway: $(head -c 80 /tmp/nb)"
else
  [ $rcn -eq 0 ] && ok "unique agent name $nm resolves" || no "unique name" "rc=$rcn"
fi

echo "== error paths (should be non-zero / error json)"
errc(){ local label="$1" code="$2"; shift 2; "$@" >/tmp/ec 2>&1; local rc=$?
  if [ $rc -eq 0 ]; then no "$label" "exited 0"; return; fi
  if [ -n "$code" ] && ! grep -q "\"$code\"" /tmp/ec; then no "$label" "rc=$rc wrong code: $(head -c 90 /tmp/ec)"; return; fi
  ok "$label (rc=$rc)"; }
errc "pane get bad id" pane_not_found   herdr pane get wX:pZZ
errc "pane read bad id" pane_not_found  herdr pane read wX:pZZ --lines 2
errc "workspace get bad" workspace_not_found herdr workspace get wZZZ
errc "tab get bad" tab_not_found        herdr tab get wZZZ:tZZ
errc "agent get bad" agent_not_found    herdr agent get nosuchagent
errc "agent wait bad" agent_not_found   herdr agent wait nosuchagent --until idle
errc "pane zoom bad" pane_not_found     herdr pane zoom wX:pZZ --on
errc "unknown subcommand" ""            herdr bogus-subcommand
herdr pane get wX:pZZ >/tmp/ej 2>&1; jq -e '.error.code' /tmp/ej >/dev/null 2>&1 && ok "error json has error.code" || no "error json" "$(head -c 100 /tmp/ej)"

echo "== lifecycle: workspace create -> tab -> pane -> read/run -> close"
create=$(herdr workspace create --label regress --no-focus 2>&1)
W=$(printf '%s' "$create" | jq -r '.result.workspace.workspace_id')
[ -n "$W" ] && [ "$W" != null ] && ok "workspace create -> $W" || { no "ws create" "$(head -c 200 <<<"$create")"; echo "aborting"; exit 1; }
PANE=$(printf '%s' "$create" | jq -r '.result.root_pane.pane_id')
[ -n "$PANE" ] && [ "$PANE" != null ] && ok "root pane -> $PANE" || no "root pane" "empty"
createlbl=$(herdr workspace get "$W" | jq -r '.result.workspace.label')
[ "$createlbl" = regress ] && ok "workspace label set on create" || no "ws label" "got '$createlbl'"

split=$(herdr pane split "$PANE" --direction right --no-focus 2>&1)
P2=$(printf '%s' "$split" | jq -r '.result.pane.pane_id')
[ -n "$P2" ] && [ "$P2" != null ] && ok "pane split -> $P2" || no "pane split" "$(head -c 200 <<<"$split")"
pc=$(herdr pane list --workspace "$W" | jq -c '.result.panes|length')
[ "$pc" = 2 ] && ok "pane count is 2 after split" || no "pane count" "got '$pc'"

herdr pane run "$P2" "echo REGRESS_MARKER_$$\n" >/dev/null 2>&1 && ok "pane run" || no "pane run" ""
sleep 1
out=$(herdr pane read "$P2" --source recent --lines 50 2>&1)
grep -q "REGRESS_MARKER_$$" <<<"$out" && ok "pane read sees output" || no "pane read" "$(head -c 120 <<<"$out")"

herdr pane rename "$P2" regress-label >/dev/null 2>&1 && ok "pane rename" || no "pane rename" ""
lbl=$(herdr pane list --workspace "$W" | jq -r --arg p "$P2" '.result.panes[]|select(.pane_id==$p)|.label')
[ "$lbl" = regress-label ] && ok "pane label reflected in list" || no "pane label" "got '$lbl'"

herdr workspace focus "$W" >/dev/null 2>&1 && ok "workspace focus" || no "workspace focus" ""
sleep 0.3
foc=$(herdr workspace list | jq -r --arg w "$W" '.result.workspaces[]|select(.workspace_id==$w)|.focused')
[ "$foc" = true ] && ok "focus reflected in workspace list" || no "focus reflected" "got '$foc'"

tc=$(herdr tab create --workspace "$W" --label regress-tab --no-focus 2>&1)
T=$(printf '%s' "$tc" | jq -r '.result.tab.tab_id')
[ -n "$T" ] && [ "$T" != null ] && ok "tab create -> $T" || no "tab create" "$(head -c 200 <<<"$tc")"
tn=$(herdr tab list --workspace "$W" | jq -r --arg t "$T" '.result.tabs[]|select(.tab_id==$t)|.label')
[ "$tn" = regress-tab ] && ok "tab label reflected" || no "tab label" "got '$tn'"

herdr pane zoom "$PANE" --on >/dev/null 2>&1 && ok "pane zoom on" || no "zoom on" ""
sleep 0.2
z=$(herdr pane layout --pane "$PANE" | jq -r '.result.layout.zoomed' 2>/dev/null)
[ "$z" = true ] && ok "zoom reflected in layout" || no "zoom reflected" "got '$z'"
herdr pane zoom "$PANE" --off >/dev/null 2>&1 && ok "pane zoom off" || no "zoom off" ""

echo "== wait-output"
( herdr pane wait-output "$PANE" --match READY_$$ --timeout 4000 >/tmp/wok 2>&1 ) &
herdr pane run "$PANE" "echo READY_$$" >/dev/null 2>&1
wait
grep -q "READY_$$" /tmp/wok && ok "pane wait-output matches live output" || no "wait-output" "$(head -c 120 /tmp/wok)"
herdr pane wait-output "$PANE" --match NEVER_$$ --timeout 600 >/tmp/wto 2>&1
[ $? -ne 0 ] && grep -q '"timeout"' /tmp/wto && ok "wait-output times out with error" || no "wait timeout" "$(head -c 120 /tmp/wto)"

herdr tab close "$T" >/dev/null 2>&1 && ok "tab close" || no "tab close" ""
herdr pane close "$P2" >/dev/null 2>&1 && ok "pane close" || no "pane close" ""
herdr workspace close "$W" >/dev/null 2>&1 && ok "workspace close" || no "workspace close" ""

gone=$(herdr workspace list | jq -r --arg w "$W" '.result.workspaces[]|select(.workspace_id==$w)|.workspace_id')
[ -z "$gone" ] && ok "workspace removed after close" || no "ws removed" "still present: $gone"

echo
echo "== summary: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
