// tiramisu/tests/engine_replay/guest_replay_cocos2dx32.c
// Synthetic engine replay harness: Cocos2d-x PE32 (Geometry Dash-style)
// WGL / OpenGL 2.x + GLEW extension probe + FMOD Core 32-bit startup.
//
// Sources:
// - Cocos2d-x 2.x/3.x CCEGLView Windows startup (WGL + GLEW + FMOD)
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef int i32;

__attribute__((dllimport)) u32 GetTickCount(void);
__attribute__((dllimport)) void* GetModuleHandleA(const char* name);
__attribute__((dllimport)) void* GetDC(void* hwnd);
__attribute__((dllimport)) void* wglCreateContext(void* hdc);
__attribute__((dllimport)) i32 wglMakeCurrent(void* hdc, void* hrc);
__attribute__((dllimport)) i32 wglDeleteContext(void* hrc);
__attribute__((dllimport)) void* wglGetProcAddress(const char* name);
__attribute__((dllimport)) const u8* glGetString(u32 name);
__attribute__((dllimport)) void glViewport(i32 x, i32 y, i32 w, i32 h);
__attribute__((dllimport)) void glClearColor(float r, float g, float b, float a);
__attribute__((dllimport)) void glClear(u32 mask);
__attribute__((dllimport)) u32 glGetError(void);
__attribute__((dllimport)) i32 FMOD_System_Create(void** sys, u32 headerversion);
__attribute__((dllimport)) i32 FMOD_System_Init(void* sys, i32 max_ch, u32 flags, void* extra);
__attribute__((dllimport)) i32 FMOD_System_Update(void* sys);
__attribute__((dllimport)) i32 FMOD_System_Release(void* sys);

int _fltused = 1;

u32 guest32_main(u32 a, u32 b, u32 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;
  if (GetTickCount() >= 0) bits |= 0x01u;
  void* mod = GetModuleHandleA(0);
  if (mod) bits |= 0x02u;
  void* hdc = GetDC(0);
  void* hrc = wglCreateContext(hdc);
  if (hrc && wglMakeCurrent(hdc, hrc)) {
    bits |= 0x04u;
    const u8* ver = glGetString(0x1F02u);
    if (ver && ver[0]) bits |= 0x08u;
    glViewport(0, 0, 1280, 720);
    glClearColor(0.1f, 0.1f, 0.2f, 1.0f);
    glClear(0x4000u);
    if (glGetError() == 0) bits |= 0x10u;
    if (wglGetProcAddress("glGenFramebuffers")) bits |= 0x20u;
    wglMakeCurrent(0, 0);
    wglDeleteContext(hrc);
  }
  void* fsys = 0;
  if (FMOD_System_Create(&fsys, 0x00020209u) == 0 && fsys) {
    if (FMOD_System_Init(fsys, 32, 0, 0) == 0 &&
        FMOD_System_Update(fsys) == 0 &&
        FMOD_System_Release(fsys) == 0) {
      bits |= 0x40u;
    }
  }
  return bits;
}
