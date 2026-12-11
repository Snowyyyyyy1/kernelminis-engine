t0=$(date +%s)
lap() { t1=$(date +%s); echo "lap $1 $((t1 - t0))s"; t0=$t1; }
i=0; while [ $i -lt 30000 ]; do i=$((i+1)); done; lap shloop
seq 1 300000 | awk '{s+=$1*$1} END{print s}'; lap awk
seq 1 200000 | sort -n | tail -1; lap sort
head -c 30000000 /dev/zero | gzip -1 | wc -c; lap gzip
head -c 30000000 /dev/zero | sha256sum; lap sha256
head -c 30000000 /dev/zero | md5sum; lap md5
find / -xdev -type f 2>/dev/null | wc -l; lap find
echo done
