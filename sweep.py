from controls import *
from PIL import ImageChops,ImageStat
import statistics,os
pkg=p.find_package('Xan.Tiramisu.MotionPreview')['PackageFullName']
def report():
 raw=p.get_file(pkg,r'\LocalState','motion-gpu.csv') or b''
 data={}
 for l in raw.splitlines():
  try:
   e,ms=l.decode().split(',');data.setdefault(int(e),[]).append(float(ms))
  except ValueError:pass
 return data
def capture():
 return Image.open(BytesIO(p.screenshot())).convert('RGB')
def scene_crop(im):
 return im.crop((20,810,1070,1030))
start,end=int(sys.argv[1]),int(sys.argv[2])
with control() as send:
 if start==1:
  click(send,880,54);sleep(.55);click(send,170,339);sleep(.4);click(send,618,221);sleep(.6)
 path=out/'motion-frame-evidence.json'
 results=json.loads(path.read_text()) if start>1 and path.exists() else {}
 for e in range(start,end+1):
  old=e-1
  first=max(0,min(old-3,16))
  click(send,1100,259+(e-first)*48+21)
  sleep(.8); a=capture();sleep(.55);b=capture()
  if e==1:
   look=b.copy();look.thumbnail((800,450));look.save(out/'look.jpg')
  region=scene_crop(a); diff=ImageChops.difference(region,scene_crop(b))
  frames=report().get(e,[])
  results[str(e)]={'gpu_samples':len(frames),'gpu_median_ms':round(statistics.median(frames),5) if frames else None,
   'changing_fraction':round(sum(diff.convert('L').histogram()[1:])/(diff.width*diff.height),5)}
  b.resize((480,270)).save(out/f'editor-{e}.jpg',quality=88)
  region.resize((350,74)).save(out/f'band-{e}.jpg')
  path.write_text(json.dumps(results,indent=2))
  print(e,results[str(e)],flush=True)
