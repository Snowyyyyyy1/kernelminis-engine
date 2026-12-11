cd /tmp
python3 - <<'PY'
import json, hashlib, zlib, sqlite3, re, math, struct, binascii, base64, itertools, collections, random, gzip, io, textwrap, datetime, decimal
d = {"a": list(range(1000)), "b": {"c": "x" * 100}, "e": [{"k": i, "v": str(i)} for i in range(100)]}
for i in range(400):
    json.loads(json.dumps(d))
for i in range(120):
    hashlib.sha256(b"x" * 100000).hexdigest(); hashlib.md5(b"y" * 100000).hexdigest(); hashlib.blake2b(b"z" * 50000).hexdigest()
for i in range(60):
    zlib.decompress(zlib.compress(b"abc" * 50000))
db = sqlite3.connect(":memory:"); db.execute("create table t(a,b)")
db.executemany("insert into t values(?,?)", [(i, str(i)) for i in range(60000)])
db.execute("create index ia on t(a)")
print(db.execute("select count(*), sum(a) from t where b like '%7%'").fetchall(), db.execute("select a from t where a between 100 and 200").fetchall()[:1])
print(sum(math.sqrt(i) * math.sin(i) for i in range(300000)))
text = "\n".join("line %d foo=%d bar=%s" % (i, i * 7, "x" * (i % 13)) for i in range(20000))
print(len(re.findall(r"foo=(\d+) bar=(x+)", text)), len(re.sub(r"\d+", "#", text)))
c = collections.Counter(random.randrange(1000) for _ in range(200000)); print(len(c))
print(sorted(random.random() for _ in range(100000))[0] >= 0)
print(decimal.Decimal(1) / decimal.Decimal(7), datetime.datetime(2020, 1, 1).isoformat(), base64.b64encode(b"q" * 1000)[:8], struct.unpack("<I", b"abcd"))
from PIL import Image, ImageFilter
im = Image.new("RGB", (640, 480))
px = im.load()
for y in range(0, 480, 4):
    for x in range(0, 640, 4):
        px[x, y] = ((x * 7) % 256, (y * 5) % 256, (x + y) % 256)
for i in range(3):
    im2 = im.filter(ImageFilter.GaussianBlur(2)).resize((320, 240)); im2.save("/tmp/t.jpg", quality=80); im2.save("/tmp/t.png"); im2.save("/tmp/t.webp")
    Image.open("/tmp/t.jpg").convert("L").tobytes(); Image.open("/tmp/t.png").load(); Image.open("/tmp/t.webp").load()
print("py-done")
PY
node -e '
const crypto=require("crypto"), zlib=require("zlib");
let h; for(let i=0;i<300;i++){h=crypto.createHash("sha256").update(Buffer.alloc(100000,i)).digest("hex");}
const o={a:Array.from({length:2000},(_, i)=>({k:i,v:"v"+i}))}; for(let i=0;i<200;i++){JSON.parse(JSON.stringify(o));}
const arr=Array.from({length:200000},(_, i)=>(i*7919)%10007); arr.sort((a,b)=>a-b);
for(let i=0;i<30;i++){zlib.gunzipSync(zlib.gzipSync(Buffer.alloc(300000,i)));}
let s=0; for(let i=0;i<3e6;i++){s+=Math.sqrt(i)*Math.sin(i);} console.log("node-done",h.slice(0,8),arr[5],s>0);
'
rm -rf /tmp/g && mkdir /tmp/g && cd /tmp/g && git init -q && git config user.email a@b.c && git config user.name n
for i in 1 2 3 4 5 6; do seq 1 3000 | sed "s/\$/ file$i/" > f$i.txt; done
git add . && git commit -qm one && git log --oneline | wc -l && git grep -c "file3" | head -2 && git grep -P "\d+7 file4" | wc -l && git diff HEAD~0 --stat | tail -1; git gc -q
openssl dgst -sha256 /tmp/t.jpg; head -c 4000000 /dev/urandom > /tmp/r.bin; openssl enc -aes-256-gcm -pbkdf2 -k pw -in /tmp/r.bin -out /tmp/r.enc 2>/dev/null; openssl enc -aes-256-cbc -pbkdf2 -k pw -in /tmp/r.bin -out /tmp/r.cbc; sha256sum /tmp/r.cbc | cut -c1-8
for i in 1 2 3; do curl -sS -o /dev/null -w "%{http_code} " https://dl-cdn.alpinelinux.org/alpine/v3.21/main/aarch64/APKINDEX.tar.gz; done; echo
ssh -V 2>&1 | head -1
apk info | wc -l; apk search -q python | head -3
echo done3
