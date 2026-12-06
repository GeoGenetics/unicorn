#!/usr/bin/env bash
set -u
build_root=/projects/caeg/people/npl206/validation_dev2_20261121/rewrite_builds_20261206
subset=/projects/caeg/people/npl206/validation_dev2_20261121/rewrite_benchmark_20261206/KapK12136/subset.coord.bam
accessions=/projects/caeg/people/npl206/validation_dev2_20261121/results/KapK12136/accessions.tsv
names=/datasets/globe_databases/ncbi/taxonomy/20250530/names.dmp
nodes=/datasets/globe_databases/ncbi/taxonomy/20250530/nodes.dmp
output_root=/tmp/unicorn_rewrite_kapk12136_reverse_20261206
python=/home/npl206/miniconda3/envs/fast-bf/bin/python
export PATH=/home/npl206/miniconda3/envs/fast-bf/bin:$PATH
if [ -e "$output_root" ]; then
  echo 'output root already exists; refusing to overwrite' >&2
  echo preflight_failed > "$build_root/benchmark_reverse_status.txt"
  exit 2
fi
available=$(df -B1 --output=avail /tmp | tail -1 | tr -d ' ')
if [ "$available" -lt 42949672960 ]; then
  echo '/tmp has less than 40 GiB free; refusing to start' >&2
  echo preflight_failed > "$build_root/benchmark_reverse_status.txt"
  exit 2
fi
args=(--bam "kapk12136=$subset" --baseline "$build_root/dev2/unicorn" --rewrite "$build_root/rewrite/unicorn" --acc2tax "$accessions" --names "$names" --nodes "$nodes" --pairs 1 --threads 10 --memory-limit 128G --timeout 900 --scratch-base /tmp --output-root "$output_root" --first-order rewrite-first)
"$python" "$build_root/benchmark_scaling_reverse.py" "${args[@]}" --dry-run > "$build_root/benchmark_reverse_preflight.json" 2> "$build_root/benchmark_reverse_preflight.err"
if [ "$?" -ne 0 ]; then
  echo preflight_failed > "$build_root/benchmark_reverse_status.txt"
  exit 2
fi
printf 'timestamp_utc\tload1\ttmp_available_bytes\tmem_available_bytes\n' > "$build_root/benchmark_reverse_monitor.tsv"
echo "started $(date -u +%FT%TZ)" > "$build_root/benchmark_reverse_status.txt"
setsid "$python" "$build_root/benchmark_scaling_reverse.py" "${args[@]}" > "$build_root/benchmark_reverse_run.log" 2>&1 &
child=$!
pgid=$(ps -o pgid= -p "$child" | tr -d ' ')
while kill -0 "$child" 2>/dev/null; do
  sleep 15
  available=$(df -B1 --output=avail /tmp | tail -1 | tr -d ' ')
  memory=$(awk '/^MemAvailable:/ {print $2*1024}' /proc/meminfo)
  load=$(awk '{print $1}' /proc/loadavg)
  printf '%s\t%s\t%s\t%s\n' "$(date -u +%FT%TZ)" "$load" "$available" "$memory" >> "$build_root/benchmark_reverse_monitor.tsv"
  if [ "$available" -lt 16106127360 ] || [ "$memory" -lt 53687091200 ]; then
    echo "resource_safety_stop $(date -u +%FT%TZ)" > "$build_root/benchmark_reverse_status.txt"
    kill -TERM -- "-$pgid" 2>/dev/null || true
    sleep 5
    kill -KILL -- "-$pgid" 2>/dev/null || true
    wait "$child" 2>/dev/null || true
    exit 3
  fi
done
wait "$child"
status=$?
echo "finished exit=$status $(date -u +%FT%TZ)" > "$build_root/benchmark_reverse_status.txt"
exit "$status"
