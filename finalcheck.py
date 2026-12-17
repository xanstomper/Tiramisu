from controls import *
from PIL import ImageDraw
r=next(i for i in p.packages() if i['PackageFullName'].startswith('Xan.Tiramisu.MotionPreview_0.0.3.0_'))
pkg=r['PackageFullName'];checks=json.loads((out/'input-checks.json').read_text())
with control() as send:
 click(send,130,54);sleep(.8);click(send,148,420)
 for i in range(14):
  s=json.load(urlopen(base+'/api/status',timeout=3))
  if s.get('running_game','').startswith('Input fixture') or s.get('last_launch_name','').startswith('Input fixture'): break
  sleep(.35)
 sleep(1)
 raw=(p.get_file(pkg,r'\LocalState','tiramisu.log') or b'').decode(errors='replace')
 for line in raw.splitlines()[-100:]:
  if any(k in line.lower() for k in ('0x1dea','guest returned','entry returned','guest exited','guest_hello.exe!','guest exit','returned normally')): print(line[-150:])
 print('normal Play status',s.get('guest_running'),s.get('running_game'),s.get('last_launch_name'),s.get('last_launch_result'))
 checks['packaged_guest_marker_in_log']='0x1dea' in raw.lower() or '00001dea' in raw.lower()
 active=p.get_file(pkg,r'\LocalState','dashboard-motion-active.ini')
 print('reloaded fields',active.splitlines()[1:3],active.splitlines()[17])
checks['active_config_survived_restart']=bool(active and active.splitlines()[1]==b'2' and active.splitlines()[17]==b'1048575')
(out/'input-checks.json').write_text(json.dumps(checks,indent=2))
