from urllib.request import Request,urlopen
from time import sleep
from io import BytesIO
from PIL import Image
from pathlib import Path
from devportal import DevicePortal
import json,sys
from contextlib import contextmanager
base='http://10.0.0.23:9127'
out=Path.home()/'tiramisu-dashboard-motion-zhAANR/out'
p=DevicePortal('10.0.0.23',timeout=6,log=lambda _:None)
def post(route,data,token=None):
 headers={'Authorization':'Bearer '+token} if token else {}
 return urlopen(Request(base+route,data=data.encode(),headers=headers),timeout=5).read()
@contextmanager
def control():
 stat=json.load(urlopen(base+'/api/status',timeout=4))
 if stat.get('guest_running'):raise RuntimeError('Xbox guest is active')
 token=post('/api/controls/pair',stat['control_code']).decode()
 try:yield lambda e:post('/api/controls/input',e,token)
 finally:post('/api/controls/leave','',token)
def key(send,n):
 send(f'k {n} 1\n');sleep(.13);send(f'k {n} 0\n');sleep(.14)
def click(send,x,y):
 send(f'a {int(x/1440*1000)} {int(y/810*1000)}\n');sleep(.18)
 send('b 0 1\n');sleep(.14);send('b 0 0\n');sleep(.28)
def snap(name):
 im=Image.open(BytesIO(p.screenshot())).convert('RGB');im.thumbnail((1280,720));im.save(out/(name+'.jpg'),quality=86)
if __name__=='__main__':
 with control() as send:
  if sys.argv[1]=='open':
   click(send,842,680);sleep(.6)
   click(send,880,54);sleep(.4)
   click(send,170,339);sleep(.35)
   click(send,618,221);sleep(.5)
   key(send,40);key(send,40);sleep(1)
  if sys.argv[1]=='key':
   for v in sys.argv[2:]:key(send,int(v))
  if sys.argv[1]=='click':click(send,float(sys.argv[2]),float(sys.argv[3]))
  snap('look')
