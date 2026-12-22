from pathlib import Path
import urllib.request
revision="f046040ce84319f6b833b5864676d0b38d9d4f09"
root="https://raw.githubusercontent.com/xanstomper/Tiramisu/"+revision+"/src/host/"
for file in ['ui.cpp','ui_controller.h','ui.h','main.cpp','dashboard_icons.inl','settings.h','settings.cpp']:
 if not Path(file).exists(): urllib.request.urlretrieve(root+file,file)
def take(file,start,end):
 return f'\n#line {start} "{file}"\n' + '\n'.join(Path(file).read_text().splitlines()[start-1:end])+'\n'
def ui(start,end):return take('ui.cpp',start,end)
Path('types.inc').write_text(take('ui.h',18,39)+take('ui.h',189,195)+take('ui_controller.h',277,504)+ui(207,256)+ui(570,572)+take('main.cpp',2955,2961)+take('settings.h',136,145)+take('settings.cpp',1869,1942))
# Windows swprintf accepts %s as wide. WASI uses the ISO C convention.
src=ui(773,808)+ui(1054,1150).replace('%s','%ls')+ui(1252,1326)+'''
      browser_status(nl);
    }
  }
}
'''+ui(1414,1465)+ui(1535,1596)+ui(1599,2106)+ui(3236,3500)
for name in ['draw_home_screen','draw_library_screen','draw_settings_screen']:
 assert 'void '+name+'()' in src
Path('renderer.inc').write_text(src)
Path('defaults.inc').write_text(take('main.cpp',3094,3119)+take('main.cpp',3123,3125)+take('main.cpp',3217,3221).replace("longan::",""))
