mkdir -p /tmp/w && cd /tmp/w
for n in 1 2 3 4 5 6 7 8; do seq 1 20000 | sed "s/\$/ line $n/" > f$n.txt; done
tar cf a.tar f*.txt && gzip -c a.tar > a.tgz && gunzip -c a.tgz | tar tf - | wc -l
cat f*.txt | grep -c "line 3"
cat f*.txt | sed 's/line/LINE/' | tr a-z A-Z | cut -d' ' -f2- | sort | uniq -c | head -3
cat f*.txt | awk '{n[$3]++} END{for(k in n) print k, n[k]}' | sort | head -3
ls -lR / 2>/dev/null | wc -l
cp -r /etc /tmp/w/etc2 && diff -r /etc /tmp/w/etc2 && echo same
dd if=/dev/urandom bs=1k count=4096 2>/dev/null | md5sum
dd if=/dev/zero bs=1k count=20000 2>/dev/null | cksum
ps | wc -l; uname -a; cat /proc/cpuinfo | head -3; mount | wc -l
i=0; while [ $i -lt 2000 ]; do /bin/true; i=$((i+1)); done
echo done2
