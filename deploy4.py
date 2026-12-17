from controls import *
def package(version):
 prefix='Xan.Tiramisu.MotionPreview_'+version+'_'
 return next((i for i in p.packages() if i['PackageFullName'].startswith(prefix)),None)
try:s=json.load(urlopen(base+'/api/status',timeout=2))
except OSError:s={}
if s.get('guest_running'):raise SystemExit('Another guest is running')
r=package('0.0.4.0')
if not r:
 old=package('0.0.3.0')
 if old:p.stop(old)
 print('updated',p.install(out/'preview.msix',extras=[Path('/tmp/tiramisu-snap279/out/dev.cer')],wait_seconds=120).get('Success'))
for _ in range(25):
 r=package('0.0.4.0')
 if r:break
 sleep(.6)
assert r
p.launch(r)
for _ in range(20):
 try:
  with control() as send:key(send,27)
  break
 except OSError:sleep(.6)
pkg=r['PackageFullName']
for _ in range(24):
 d=p.get_file(pkg,r'\LocalState','motion-interactions.csv') or b''
 if len(d.splitlines())>=20:break
 sleep(.75)
(out/'ui-render-results.csv').write_bytes(d)
print(d.decode())
