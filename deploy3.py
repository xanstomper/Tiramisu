from controls import *
r=p.find_package('Xan.Tiramisu.MotionPreview')
s=json.load(urlopen(base+'/api/status',timeout=4))
if s.get('guest_running'):raise SystemExit('Another guest is active')
p.stop(r)
print('install',p.install(out/'preview.msix',extras=[Path('/tmp/tiramisu-snap279/out/dev.cer')],wait_seconds=120).get('Success'))
for _ in range(25):
 r=p.find_package('Xan.Tiramisu.MotionPreview')
 if r and '_0.0.3.0_' in r['PackageFullName']: break
 sleep(1)
else:raise SystemExit('Update registration did not complete')
sleep(2);p.launch(r);sleep(5)
with control() as send:key(send,27)
print('preview 3 ready')
