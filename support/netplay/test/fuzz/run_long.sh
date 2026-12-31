#!/usr/bin/env bash
# run_long.sh [seconds]: the third-party decoders (libxmp, dr_mp3) longer,
# four workers each, small inputs first (the corpus' big ones only later)
cd "$(dirname "$0")"
t=${1:-1800}
mkdir -p art
for f in fuzz_xmp fuzz_mp3; do
	./$f -max_total_time=$t -max_len=16384 -len_control=200 -rss_limit_mb=2048 -timeout=10 -fork=4 -ignore_crashes=1 \
		-artifact_prefix=art/$f- corpus/$f > art/$f-long.log 2>&1 &
done
wait
for f in fuzz_xmp fuzz_mp3; do
	echo "== $f: $(grep -oE 'exec/s: [0-9]+' art/$f-long.log | tail -1), $(grep -oE 'cov: [0-9]+' art/$f-long.log | tail -1), crashes: $(grep -oE 'crashes: [0-9]+' art/$f-long.log | tail -1)"
	grep -E '^==[0-9]+==ERROR|SUMMARY' art/$f-long.log | head -4
done
ls art/ | grep -E 'crash|leak|timeout|oom' || echo "no crashes"
