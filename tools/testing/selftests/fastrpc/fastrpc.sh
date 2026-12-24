#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Functional adapter for the separately installed Qualcomm FastRPC payload.

SELF_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$SELF_DIR/../kselftest/ktap_helpers.sh"

export LC_ALL=C
DOMAINS=${FASTRPC_DOMAINS:-"adsp mdsp sdsp cdsp"}
PD_MODES=${FASTRPC_PD_MODES:-"signed unsigned"}
DEV_ROOT=${FASTRPC_DEV_ROOT:-/dev}
SYS_ROOT=${FASTRPC_SYS_ROOT:-/sys}
TEST_BIN=${FASTRPC_TEST_BIN:-fastrpc_test}
CAPS_BIN=${FASTRPC_CAPS_BIN:-$SELF_DIR/fastrpc_caps}
RUN_TIMEOUT=${FASTRPC_TIMEOUT:-120}
CAPS_TIMEOUT=${FASTRPC_CAPS_TIMEOUT:-15}
START_LISTENERS=${FASTRPC_START_LISTENERS:-1}
TRUST_UNKNOWN_PD=${FASTRPC_TRY_UNKNOWN_PD:-0}
TEST_LIBDIR=${FASTRPC_TEST_LIBDIR:-/usr/lib/fastrpc_test}
SKEL_BASE=${FASTRPC_SKEL_BASE:-/usr/share/fastrpc_test}
functional_passes=0
listener_pid=
run_pid=

fatal()
{
	ktap_exit_fail_msg "$*"
}

cleanup()
{
	if [ -n "$run_pid" ]; then
		kill -TERM "$run_pid" 2>/dev/null || :
		wait "$run_pid" 2>/dev/null || :
	fi
	if [ -n "$listener_pid" ]; then
		stop_listener
	fi
}

emit()
{
	case "$1" in
	PASS) ktap_test_pass "$2" ;;
	SKIP) ktap_test_skip "$2: $3" ;;
	FAIL) ktap_test_fail "$2: $3" ;;
	esac
}

group_result()
{
	for test_name in libcalculator.so libhap_example.so libmultithreading.so invocation; do
		emit "$1" "$domain/$pd/$test_name" "$2"
	done
}

domain_result()
{
	for pd in $PD_MODES; do
		group_result "$1" "$2"
	done
}

bounded()
{
	limit=$1
	log=$2
	shift 2
	timeout -k 5 "$limit" "$@" >"$log" 2>&1 &
	run_pid=$!
	wait "$run_pid"
	bounded_rc=$?
	run_pid=
	return "$bounded_rc"
}

start_listener()
{
	[ "$START_LISTENERS" = 1 ] || return 0
	if pgrep -x "$daemon" >/dev/null 2>&1; then
		ktap_print_msg "Using existing $daemon"
		return 0
	else
		pgrep_rc=$?
		[ "$pgrep_rc" -eq 1 ] || return 1
	fi
	command -v "$daemon" >/dev/null 2>&1 || return 4
	"$daemon" >"$LOG_DIR/$domain-listener.log" 2>&1 &
	listener_pid=$!
	sleep 1
	kill -0 "$listener_pid" 2>/dev/null
}

stop_listener()
{
	[ -n "$listener_pid" ] || return 0
	kill -TERM "$listener_pid" 2>/dev/null || :
	# dsprpcd is a foreground process. Bound shutdown without touching an
	# already running system service; only the PID we started is owned here.
	for attempt in 1 2 3 4 5; do
		kill -0 "$listener_pid" 2>/dev/null || break
		sleep 1
	done
	kill -KILL "$listener_pid" 2>/dev/null || :
	wait "$listener_pid" 2>/dev/null || :
	listener_pid=
}

ktap_print_header
for val in "$RUN_TIMEOUT" "$CAPS_TIMEOUT"; do
	case "$val" in ''|*[!0-9]*) fatal "Timeouts must be positive integer seconds" ;; esac
	[ "$val" -gt 0 ] 2>/dev/null || fatal "Timeouts must be positive integer seconds"
done
case "$START_LISTENERS:$TRUST_UNKNOWN_PD" in
0:0|0:1|1:0|1:1) ;;
*) fatal "Listener and unknown-PD switches must be 0 or 1" ;;
esac
domain_count=0
for domain in $DOMAINS; do
	case "$domain" in adsp|mdsp|sdsp|cdsp) ;; *) fatal "Unknown domain: $domain" ;; esac
	domain_count=$((domain_count + 1))
done
mode_count=0
for pd in $PD_MODES; do
	case "$pd" in signed|unsigned) ;; *) fatal "Unknown PD mode: $pd" ;; esac
	mode_count=$((mode_count + 1))
done
[ "$domain_count" -gt 0 ] && [ "$mode_count" -gt 0 ] || fatal "Empty test selection"
ktap_set_plan "$((domain_count * mode_count * 4))"

for util in awk timeout mktemp sed cat; do
	command -v "$util" >/dev/null 2>&1 || {
		for domain in $DOMAINS; do domain_result SKIP "Missing command: $util"; done
		ktap_print_totals
		exit "$KSFT_SKIP"
	}
done
if [ "$START_LISTENERS" = 1 ] && ! command -v pgrep >/dev/null 2>&1; then
	fatal "pgrep required for listener ownership; or set FASTRPC_START_LISTENERS=0"
fi
LOG_BASE=${FASTRPC_LOG_DIR:-${TMPDIR:-/tmp}}
mkdir -p "$LOG_BASE" || fatal "Cannot create log directory: $LOG_BASE"
LOG_DIR=$(mktemp -d "$LOG_BASE/fastrpc-ksft.XXXXXX") || fatal "Cannot create run directory"
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
ktap_print_msg "Evidence: $LOG_DIR"
dmesg >"$LOG_DIR/dmesg-before.log" 2>&1 || :
for remote in "$SYS_ROOT"/class/remoteproc/remoteproc*; do
	[ -r "$remote/state" ] || continue
	printf '%s: %s %s\n' "$remote" "$(cat "$remote/name")" "$(cat "$remote/state")"
done >"$LOG_DIR/remoteproc.log"
sed 's/^/# /' "$LOG_DIR/remoteproc.log"
for endpoint in "$DEV_ROOT"/fastrpc-*; do
	[ -e "$endpoint" ] && ktap_print_msg "Endpoint: $endpoint"
done

for domain in $DOMAINS; do
	case "$domain" in
	adsp) domain_id=0; daemon=adsprpcd; override_arch=${FASTRPC_ARCH_ADSP:-${FASTRPC_ARCH:-}} ;;
	mdsp) domain_id=1; daemon=mdsprpcd; override_arch=${FASTRPC_ARCH_MDSP:-${FASTRPC_ARCH:-}} ;;
	sdsp) domain_id=2; daemon=sdsprpcd; override_arch=${FASTRPC_ARCH_SDSP:-${FASTRPC_ARCH:-}} ;;
	cdsp) domain_id=3; daemon=cdsprpcd; override_arch=${FASTRPC_ARCH_CDSP:-${FASTRPC_ARCH:-}} ;;
	esac
	endpoint=$DEV_ROOT/fastrpc-$domain
	[ -e "$endpoint" ] || endpoint=$endpoint-secure
	if [ ! -e "$endpoint" ]; then
		if [ -n "${FASTRPC_DOMAINS:-}" ]; then
			domain_result FAIL "Explicitly requested domain has no FastRPC endpoint"
		else
			domain_result SKIP "No FastRPC endpoint"
		fi
		continue
	fi
	if [ ! -c "$endpoint" ]; then
		domain_result FAIL "Endpoint is not a character device: $endpoint"
		continue
	fi
	if ! command -v "$TEST_BIN" >/dev/null 2>&1 || [ ! -x "$CAPS_BIN" ]; then
		domain_result SKIP "Install fastrpc-tests and build fastrpc_caps"
		continue
	fi
	bounded "$CAPS_TIMEOUT" "$LOG_DIR/$domain-capabilities.log" "$CAPS_BIN" "$endpoint"
	cap_rc=$?
	if [ "$cap_rc" -ne 0 ]; then
		domain_result FAIL "Capability query/open failed (exit $cap_rc); see capability log"
		continue
	fi
	arch=$(sed -n 's/^arch=//p' "$LOG_DIR/$domain-capabilities.log")
	unsigned=$(sed -n 's/^unsigned=//p' "$LOG_DIR/$domain-capabilities.log")
	case "$unsigned" in
	0x0|0x1|unknown) ;;
	*) domain_result FAIL "Malformed capabilities"; continue ;;
	esac
	case "$arch" in
	unknown) ;;
	0x*)
		hex=${arch#0x}
		case "$hex" in
		''|*[!0-9a-fA-F]*)
			domain_result FAIL "Malformed architecture capability"
			continue
			;;
		esac
		;;
	*) domain_result FAIL "Missing architecture capability"; continue ;;
	esac
	case "$arch" in
	0x68) arch=v68 ;;
	0x75) arch=v75 ;;
	*) arch= ;;
	esac
	case "$override_arch" in
	'') ;;
	v68|v75) arch=$override_arch ;;
	*) domain_result FAIL "Invalid architecture override: $override_arch"; continue ;;
	esac
	case "$arch" in
	v68|v75) ;;
	*)
		domain_result SKIP \
			"No confirmed compatible skeleton; set FASTRPC_ARCH or its uppercase domain override"
		continue
		;;
	esac
	missing=
	for name in calculator hap_example multithreading; do
		[ -r "$TEST_LIBDIR/lib$name.so" ] || missing="$missing lib$name.so"
		[ -r "$SKEL_BASE/$arch/lib${name}_skel.so" ] ||
			missing="$missing ${arch}/lib${name}_skel.so"
	done
	if [ -n "$missing" ]; then
		domain_result SKIP "Missing test fixtures:$missing"
		continue
	fi
	# Preserve firmware shell/library locations provided by the base image.
	saved_dsp_path=${DSP_LIBRARY_PATH:-}
	saved_ld_path=${LD_LIBRARY_PATH:-}
	DSP_LIBRARY_PATH="$SKEL_BASE/$arch${saved_dsp_path:+;$saved_dsp_path}"
	LD_LIBRARY_PATH="$TEST_LIBDIR${saved_ld_path:+:$saved_ld_path}"
	export DSP_LIBRARY_PATH LD_LIBRARY_PATH
	start_listener
	listener_rc=$?
	if [ "$listener_rc" -ne 0 ]; then
		if [ "$listener_rc" -eq 4 ]; then
			domain_result SKIP \
				"Missing $daemon; provision the listener or use FASTRPC_START_LISTENERS=0"
		else
			domain_result FAIL "Listener $daemon exited; see listener log"
		fi
	else
		for pd in $PD_MODES; do
			pd_id=0
			if [ "$pd" = unsigned ]; then
				pd_id=1
				if [ "$unsigned" = 0x0 ]; then
					group_result SKIP "Firmware reports unsigned PD unsupported"
					continue
				fi
				if [ "$unsigned" = unknown ] && [ "$TRUST_UNKNOWN_PD" != 1 ]; then
					group_result SKIP \
						"Unsigned PD support unknown; explicit opt-in required"
					continue
				fi
			fi
			log=$LOG_DIR/$domain-$pd.log
			ktap_print_msg "$domain/$pd arch=$arch"
			bounded "$RUN_TIMEOUT" "$log" "$TEST_BIN" \
				-d "$domain_id" -U "$pd_id" -t linux -a "$arch"
			rc=$?
			if ! awk -v rc="$rc" -f "$SELF_DIR/results.awk" "$log" >"$log.results"; then
				group_result FAIL "Cannot parse payload results"
				continue
			fi
			while IFS='|' read -r status test_name detail; do
				emit "$status" "$domain/$pd/$test_name" "$detail; log=$log"
				if [ "$status" = PASS ] && [ "$test_name" != invocation ]; then
					functional_passes=$((functional_passes + 1))
				fi
			done <"$log.results"
		done
	fi
	stop_listener
	DSP_LIBRARY_PATH=$saved_dsp_path
	LD_LIBRARY_PATH=$saved_ld_path
done

dmesg >"$LOG_DIR/dmesg-after.log" 2>&1 || :
ktap_print_totals
[ "$((KTAP_CNT_PASS + KTAP_CNT_FAIL + KTAP_CNT_SKIP))" -eq "$KSFT_NUM_TESTS" ] || exit "$KSFT_FAIL"
[ "$KTAP_CNT_FAIL" -eq 0 ] || exit "$KSFT_FAIL"
[ "$functional_passes" -gt 0 ] || exit "$KSFT_SKIP"
exit "$KSFT_PASS"
