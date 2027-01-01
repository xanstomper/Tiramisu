
// tiramisu/src/guest/guest_winmm.c
// Proves winmm!timeGetTime actually advances and timeBeginPeriod is
// accepted. Clock polling is bounded so a frozen clock cannot hang the test.
// Returns a bitmask:
//   0x01 timeBeginPeriod(1) accepted
//   0x02 clock nondecreasing
//   0x04 clock advances
//   0x08 waveOutGetNumDevs answers 1 (one real output device)
//   0x10 timeGetDevCaps returns sane min/max
//   0x20 mciSendStringW fails visibly (263), no crash

typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned long long u64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) u32 GSTD timeGetTime(void);
__attribute__((dllimport)) u32 GSTD timeBeginPeriod(u32 ms);
__attribute__((dllimport)) u32 GSTD timeEndPeriod(u32 ms);
__attribute__((dllimport)) u32 GSTD timeGetDevCaps(void* caps, u32 size);
__attribute__((dllimport)) u32 GSTD waveOutGetNumDevs(void);
__attribute__((dllimport)) u32 GSTD mciSendStringW(
    const u16* cmd, u16* ret, u32 ret_len, void* hwnd);

u32 GSTD guest_winmm_main(u64 a, u64 b, u64 c) {
  (void)a;
  (void)b;
  (void)c;

  u32 bits = 0;

  // 1. Raise timer resolution.
  if (timeBeginPeriod(1) == 0)
    bits |= 0x01u;

  // 2. Wait for the clock to advance, but never spin indefinitely.
  const u32 t0 = timeGetTime();
  u32 previous = t0;
  u32 t1 = t0;
  u32 monotonic = 1;
  u32 advanced = 0;

  for (u32 attempts = 0; attempts < 10000000u; ++attempts) {
    t1 = timeGetTime();

    if (t1 < previous)
      monotonic = 0;

    if (t1 != t0) {
      advanced = 1;
      break;
    }

    previous = t1;
  }

  if (monotonic)
    bits |= 0x02u;

  if (advanced && t1 > t0)
    bits |= 0x04u;

  // 3. Legacy device probe.
  if (waveOutGetNumDevs() == 1)
    bits |= 0x08u;

  // 4. TIMECAPS sanity check.
  u32 caps[2] = {0, 0};

  if (timeGetDevCaps(caps, (u32)sizeof(caps)) == 0 &&
      caps[0] >= 1 && caps[1] >= caps[0])
    bits |= 0x10u;

  // 5. MCI fails visibly with the "no such device" code, without crashing.
  const u16 cmd[] = {
      'o', 'p', 'e', 'n', ' ', 'f', 'o', 'o', ' ',
      't', 'y', 'p', 'e', ' ', 'b', 'a', 'r', 'b', 'a', 'z', 0
  };

  u16 ret[32];

  if (mciSendStringW(cmd, ret, 32, 0) == 263)
    bits |= 0x20u;

  timeEndPeriod(1);

  return bits;
}
