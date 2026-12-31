#!/usr/bin/env bash
# run_all.sh [seconds]: every harness at once for that long (default 600);
# a crash's input lands in art/<harness>-crash-*; prints each one's end.
cd "$(dirname "$0")"
t=${1:-600}
mkdir -p art
for f in fuzz_proto fuzz_bsx fuzz_program fuzz_score fuzz_mp3 fuzz_xmp; do
	mkdir -p corpus/$f
	./$f -max_total_time=$t -max_len=65536 -rss_limit_mb=2048 -timeout=10 -print_final_stats=1 \
		-artifact_prefix=art/$f- corpus/$f > art/$f.log 2>&1 &
done
wait
for f in fuzz_proto fuzz_bsx fuzz_program fuzz_score fuzz_mp3 fuzz_xmp; do
	echo "== $f: $(grep -E 'stat::number_of_executed_units' art/$f.log | sed 's/.*: *//') runs, cov $(grep -oE 'cov: [0-9]+' art/$f.log | tail -1)"
	grep -E '^==[0-9]+==ERROR|SUMMARY|Test unit written' art/$f.log | head -4
done
ls art/ | grep -E 'crash|leak|timeout|oom' || echo "no crashes"
