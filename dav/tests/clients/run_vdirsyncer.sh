#!/bin/sh
# SPDX-License-Identifier: MIT
# Two-way sync between the Syncd DAV server and plain folders with vdirsyncer,
# a real CalDAV/CardDAV sync client. Checks discovery, download, upload,
# update and delete in both directions.
#
#     pip install vdirsyncer
#     sh run_vdirsyncer.sh http://127.0.0.1:8008/ USER PASSWORD
#
# It uploads and removes scratch items named syncd-vdirtest-*. Everything else
# in the collections is downloaded into a temp folder and left alone.
set -u
URL=$1; USER_=$2; PASS=$3
HERE=$(cd "$(dirname "$0")" && pwd)
DIR=$(mktemp -d /tmp/syncd-vdir.XXXXXX)
CONF=$DIR/config
sed -e "s|@URL@|$URL|g" -e "s|@USER@|$USER_|g" -e "s|@PASSWORD@|$PASS|g" -e "s|@DIR@|$DIR|g" "$HERE/vdirsyncer.conf.in" > "$CONF"
VD="${VDIRSYNCER:-vdirsyncer} -c $CONF"
fails=0
check() { if [ "$2" = "0" ]; then echo "PASS  $1"; else echo "FAIL  $1"; fails=$((fails+1)); fi; }

yes | $VD discover > "$DIR/discover.log" 2>&1; check "discover (calendar, tasks, contacts found)" $?
$VD sync > "$DIR/sync1.log" 2>&1; check "first sync" $?
for c in calendar tasks; do [ -d "$DIR/calendars/$c" ]; check "local folder for $c" $?; done
[ -d "$DIR/contacts/contacts" ]; check "local folder for contacts" $?

# local -> server
printf 'BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//syncd//vdirtest//EN\r\nBEGIN:VEVENT\r\nUID:syncd-vdirtest-ev\r\nDTSTAMP:20261218T000000Z\r\nDTSTART:20261226T100000Z\r\nDTEND:20261226T110000Z\r\nSUMMARY:vdirsyncer event\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n' > "$DIR/calendars/calendar/syncd-vdirtest-ev.ics"
printf 'BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//syncd//vdirtest//EN\r\nBEGIN:VTODO\r\nUID:syncd-vdirtest-td\r\nDTSTAMP:20261218T000000Z\r\nDUE;VALUE=DATE:20261231\r\nSUMMARY:vdirsyncer task\r\nSTATUS:NEEDS-ACTION\r\nEND:VTODO\r\nEND:VCALENDAR\r\n' > "$DIR/calendars/tasks/syncd-vdirtest-td.ics"
printf 'BEGIN:VCARD\r\nVERSION:3.0\r\nUID:syncd-vdirtest-vc\r\nFN:Vdir Tester\r\nN:Tester;Vdir;;;\r\nTEL;TYPE=CELL:+1 555 0100\r\nEND:VCARD\r\n' > "$DIR/contacts/contacts/syncd-vdirtest-vc.vcf"
# a second scratch item in each collection: vdirsyncer refuses to sync a side that was emptied completely
printf 'BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//syncd//vdirtest//EN\r\nBEGIN:VEVENT\r\nUID:syncd-vdirtest-keep-ev\r\nDTSTAMP:20261218T000000Z\r\nDTSTART;VALUE=DATE:20261227\r\nSUMMARY:vdirsyncer keeper\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n' > "$DIR/calendars/calendar/syncd-vdirtest-keep-ev.ics"
printf 'BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//syncd//vdirtest//EN\r\nBEGIN:VTODO\r\nUID:syncd-vdirtest-keep-td\r\nDTSTAMP:20261218T000000Z\r\nSUMMARY:vdirsyncer keeper task\r\nEND:VTODO\r\nEND:VCALENDAR\r\n' > "$DIR/calendars/tasks/syncd-vdirtest-keep-td.ics"
printf 'BEGIN:VCARD\r\nVERSION:3.0\r\nUID:syncd-vdirtest-keep-vc\r\nFN:Vdir Keeper\r\nN:Keeper;Vdir;;;\r\nEND:VCARD\r\n' > "$DIR/contacts/contacts/syncd-vdirtest-keep-vc.vcf"
$VD sync > "$DIR/sync2.log" 2>&1; check "upload event, task and contact" $?

get() { curl -s -o "$DIR/got" -w '%{http_code}' -u "$USER_:$PASS" "$1"; }
# the first device home the server lists
BASE=${URL%/}$(curl -s -u "$USER_:$PASS" -X PROPFIND -H 'Depth: 1' "${URL%/}/dav/devices/" | grep -o '<D:href>/dav/devices/[^/<]*/</D:href>' | head -1 | sed 's|<D:href>||;s|/</D:href>||')
echo "      device home: $BASE"
[ "$(get "$BASE/calendar/syncd-vdirtest-ev.ics")" = 200 ] && grep -q "vdirsyncer event" "$DIR/got"; check "server has the event" $?
[ "$(get "$BASE/tasks/syncd-vdirtest-td.ics")" = 200 ] && grep -q "vdirsyncer task" "$DIR/got"; check "server has the task" $?
[ "$(get "$BASE/contacts/syncd-vdirtest-vc.vcf")" = 200 ] && grep -q "Vdir Tester" "$DIR/got"; check "server has the contact" $?

# server -> local: change the contact on the server, delete the task on the server
sed 's/Vdir Tester/Vdir Tester Changed/' "$DIR/got" > "$DIR/changed.vcf"
code=$(curl -s -o /dev/null -w '%{http_code}' -u "$USER_:$PASS" -X PUT -H 'Content-Type: text/vcard' --data-binary @"$DIR/changed.vcf" "$BASE/contacts/syncd-vdirtest-vc.vcf")
[ "$code" = 204 ]; check "change the contact on the server (HTTP $code)" $?
code=$(curl -s -o /dev/null -w '%{http_code}' -u "$USER_:$PASS" -X DELETE "$BASE/tasks/syncd-vdirtest-td.ics")
[ "$code" = 204 ]; check "delete the task on the server (HTTP $code)" $?
$VD sync > "$DIR/sync3.log" 2>&1; check "sync after server-side changes" $?
grep -q "Vdir Tester Changed" "$DIR/contacts/contacts/syncd-vdirtest-vc.vcf" 2>/dev/null; check "local contact picked up the change" $?
[ ! -e "$DIR/calendars/tasks/syncd-vdirtest-td.ics" ]; check "local task was removed" $?

# local -> server: edit the event, delete the contact
sed -i 's/vdirsyncer event/vdirsyncer event edited/' "$DIR/calendars/calendar/syncd-vdirtest-ev.ics"
rm -f "$DIR/contacts/contacts/syncd-vdirtest-vc.vcf"
$VD sync > "$DIR/sync4.log" 2>&1; check "sync after local changes" $?
[ "$(get "$BASE/calendar/syncd-vdirtest-ev.ics")" = 200 ] && grep -q "event edited" "$DIR/got"; check "server has the edited event" $?
[ "$(get "$BASE/contacts/syncd-vdirtest-vc.vcf")" = 404 ]; check "server no longer has the contact" $?

rm -f "$DIR"/calendars/calendar/syncd-vdirtest-* "$DIR"/calendars/tasks/syncd-vdirtest-* "$DIR"/contacts/contacts/syncd-vdirtest-*
$VD sync --force-delete > "$DIR/sync5.log" 2>&1; check "cleanup sync" $?
[ "$(get "$BASE/calendar/syncd-vdirtest-ev.ics")" = 404 ] && [ "$(get "$BASE/tasks/syncd-vdirtest-keep-td.ics")" = 404 ] && [ "$(get "$BASE/contacts/syncd-vdirtest-keep-vc.vcf")" = 404 ]; check "scratch items removed from the server" $?

echo
if [ $fails = 0 ]; then echo "RESULT: PASS (logs in $DIR)"; else echo "RESULT: FAIL ($fails failed; logs in $DIR)"; fi
exit $fails
