from devportal import DevicePortal
from urllib.request import urlopen
from pathlib import Path
from time import sleep
import json,sys
p=DevicePortal('10.0.0.23',timeout=12,log=lambda _:None)
root=Path.home()/'tiramisu-dashboard-motion-zhAANR'
out=root/'out'
if sys.argv[1]=='install':
 try: status=json.load(urlopen('http://10.0.0.23:9127/api/status',timeout=3))
 except OSError: status={}
 if status.get('guest_running'):raise SystemExit('Xbox running another guest')
 if not p.find_package('Xan.Tiramisu.MotionPreview') or sys.argv[2]!='0.0.1.0':
  print('installed',p.install(out/'preview.msix',extras=[Path('/tmp/tiramisu-snap279/out/dev.cer')],wait_seconds=130).get('Success'))
 pkg=p.find_package('Xan.Tiramisu.MotionPreview')
 if not pkg or not pkg['PackageFullName'].startswith('Xan.Tiramisu.MotionPreview_'+sys.argv[2]+'_'):raise SystemExit('Unexpected private package')
 p.launch(pkg);print('launched',sys.argv[2])
elif sys.argv[1]=='capture':
 pkg=p.find_package('Xan.Tiramisu.MotionPreview')
 print('private files',list((p.listing(pkg['PackageFullName'],r'\LocalState') or {}).keys())[:50])
 frame=p.screenshot()
 print('device screenshot bytes',len(frame or b''))
 if frame: (out/'editor-capture.jpg').write_bytes(frame)
