from controls import *
from PIL import ImageChops
from statistics import median
r=next(i for i in p.packages() if i['PackageFullName'].startswith('Xan.Tiramisu.MotionPreview_0.0.3.0_'))
assert '_0.0.3.0_' in r['PackageFullName']
pkg=r['PackageFullName']
def cfg(n):
 l=p.listing(pkg,r'\LocalState') or {}
 f='dashboard-motion-'+n+'.ini'
 if f not in l:return None
 data=(p.get_file(pkg,r'\LocalState',f) or b'').decode().splitlines()
 assert data[0]=='TiramisuMotion 2'
 return list(map(int,data[1:]))
def choose_tab(send,i):click(send,844+15+i*104+50,217)
def at(send,idx,prior,count):
 first=max(0,min(prior-3,count-7));j=idx-first
 assert 0<=j<7,(idx,first)
 click(send,1220,259+48*j+21)
def open_editor(send):
 click(send,880,54);sleep(.4);click(send,170,339);sleep(.28);click(send,618,221);sleep(.5)
def frame():
 return Image.open(BytesIO(p.screenshot())).convert('RGB')
def sanitize(im):
 # Remove the LAN transfer address from the private fixture dashboard preview.
 im=im.copy()
 from PIL import ImageDraw
 ImageDraw.Draw(im).rectangle((770,552,1040,609),fill=(24,26,33))
 return im
def proof(name,im):
 im.thumbnail((1280,720));im.save(out/(name+'.jpg'),quality=89)
path=out/'input-checks.json'
checks=json.loads(path.read_text()) if path.exists() else {}
with control() as send:
 mode=sys.argv[1]
 if mode=='gallery':
  open_editor(send);click(send,40+157+70,670);sleep(1.4)
  a=frame();sleep(.8);b=frame();tiles=[]
  for i in range(5):
   x=(40+i*157)*1920//1440
   crop=(x+5,842,x+184,959)
   d=ImageChops.difference(a.crop(crop),b.crop(crop)).convert('L')
   tiles.append(round(sum(d.histogram()[1:])/(d.width*d.height),4))
  checks['five_thumbnail_changed_fractions']=tiles
  proof('silk-dashboard',sanitize(b))
  print('thumbnails',tiles)
 elif mode=='interactions':
  choose_tab(send,1)
  for i in range(20):at(send,i,max(0,i-1),22)
  choose_tab(send,4);at(send,4,0,12);sleep(.4)
  saved=cfg('1')
  print('slot fields', (saved[0],saved[16]) if saved else None)
  assert saved is not None and saved[0]==2 and saved[16]==(1<<20)-1
  before=cfg('active')
  click(send,1240,657);sleep(.4)
  assert cfg('active')==before
  checks['all_interaction_flags_saved']=True;checks['cancel_preserved_active']=True
 elif mode=='apply':
  open_editor(send);choose_tab(send,4);at(send,5,0,12)
  click(send,968,657);sleep(.5)
  active=cfg('active');assert active==cfg('1') and active[0]==2 and active[16]==(1<<20)-1
  checks['preset_loaded_and_applied']=True
  click(send,135,55);sleep(.9)
  # Exercise focus, cover transitions, page blur and scrolling with the launcher keyboard path.
  key(send,39);key(send,39);click(send,321,55);sleep(.8)
  for i in range(3):key(send,40)
  sleep(.5);proof('library-after-input',sanitize(frame()))
  checks['launcher_keyboard_and_pointer_used']=True
 elif mode=='reduce':
  open_editor(send);choose_tab(send,2);at(send,6,0,9)
  click(send,968,657);sleep(.6)
  c=cfg('active');assert c and c[13]==1
  a=frame();sleep(.8);b=frame()
  region=(26,945,1080,1010);diff=ImageChops.difference(a.crop(region),b.crop(region)).convert('L')
  checks['reduced_background_changed_fraction']=round(sum(diff.histogram()[1:])/(diff.width*diff.height),5)
  print('reduced',checks['reduced_background_changed_fraction'])
  open_editor(send);choose_tab(send,4);at(send,5,0,12);click(send,968,657);sleep(.4)
  assert cfg('active')==cfg('1')
path.write_text(json.dumps(checks,indent=2))
