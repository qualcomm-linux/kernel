# SPDX-License-Identifier: GPL-2.0-only
# Accept only individual library verdicts, never a success summary alone.
# Output: status|test|reason. Read by fastrpc.sh; also tested on the host.
BEGIN {
	names[1] = "libcalculator.so"
	names[2] = "libhap_example.so"
	names[3] = "libmultithreading.so"
}
function record(path, status, name) {
	name = path
	sub(/^.*\//, "", name)
	for (i = 1; i <= 3; i++) {
		if (name == names[i]) {
			count[name]++
			verdict[name] = status
			return
		}
	}
	unexpected++
}
/^\[(PASS|FAIL|SKIP)\] / {
	status = $1
	gsub(/[\[\]]/, "", status)
	record($2, status)
}
/^Success in / { record($3, "PASS") }
/^Test failed with error code .* in / { record($NF, "FAIL") }
END {
	for (n = 1; n <= 3; n++) {
		name = names[n]
		if (count[name] != 1) {
			print "FAIL|" name "|missing or duplicate library verdict"
			bad++
		} else {
			print verdict[name] "|" name "|payload verdict"
			if (verdict[name] == "FAIL")
				bad++
			if (verdict[name] == "PASS")
				passed++
		}
	}
	if (rc != 0 || bad || unexpected)
		print "FAIL|invocation|exit=" rc "; invalid, failed or unexpected results=" (bad + unexpected)
	else if (!passed)
		print "SKIP|invocation|all payload tests skipped"
	else
		print "PASS|invocation|all expected library verdicts accounted for"
}
