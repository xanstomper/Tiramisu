from controls import *
r=next(r for r in p.packages() if r['PackageFullName'].startswith('Xan.Tiramisu.MotionPreview_0.0.3.0_'))
pkg=r['PackageFullName'];active='dashboard-motion-active.ini'
before=p.get_file(pkg,r'\LocalState',active)
assert before and before.splitlines()[1]==b'2'
assert not json.load(urlopen(base+'/api/status'))['guest_running']
p.stop(r);sleep(2);p.launch(r);sleep(4)
with control() as send:
 key(send,27);sleep(1.2)
 # Inspect the active effect through Settings after cold launch.
 click(send,880,54);sleep(.4);click(send,170,339);click(send,618,221);sleep(.8)
 snap('restart-editor')
 assert before==p.get_file(pkg,r'\LocalState',active)
 click(send,1240,657);click(send,135,55);sleep(.9)
 snap('before-normal-play')
 click(send,155,381)
 sleep(1)
 s=json.load(urlopen(base+'/api/status'))
 print('first Play',s.get('last_launch_name'),s.get('last_launch_result'),s.get('running_game'))
