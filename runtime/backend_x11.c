/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the GNU Affero General Public License v3.0, see LICENSE.txt and NOTICE.txt.
   Forks and derived works have to keep the credit to SwitchRecomp by MZ Labs and the startup screen. */
/* X11 + GLX 4.3 backend, the linux version of backend_win32.c (wayland desktops run it through XWayland).
   controllers come from SDL2, loaded at run time like XInput on windows. F1 help F3 screenshot F4 fps limit F5
   trace F8 full res screenshot F11/Alt+Enter fullscreen Esc quit. the Xvfb tests run on this too (screenshots,
   scripted input) */
#include "rt.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <GL/glx.h>
#include <dlfcn.h>
#include <dirent.h>
#include <time.h>
#include <zlib.h>
#include "f6_joycon_images.h"

static Display* dpy; static Window win; static Atom wm_delete, a_state, a_fs; static Cursor g_blank;
static volatile int g_ww=1280, g_wh=720; static int g_fullscreen=0, g_want_fs=1;
static int g_seconds=0, g_maxframes=-1; static char g_shot[1024]; static u64 g_start; static u64 g_press=0, g_press_at=0, g_press_len=300;
static char g_script[1024]; static char g_title[256]; static volatile int g_shot_req;
static u64 keys_held;
extern int g_opt_fps;

void backend_ini(const char* k, const char* v){
  if(!strcmp(k,"fullscreen")) g_want_fs=atoi(v);
  else if(!strcmp(k,"seconds")) g_seconds=atoi(v);
  else if(!strcmp(k,"frames")) g_maxframes=atoi(v);
  else if(!strcmp(k,"shot")) strncpy(g_shot,v,1023);
  else if(!strcmp(k,"press")) g_press=strtoull(v,NULL,16);
  else if(!strcmp(k,"press_at")) g_press_at=strtoull(v,NULL,10);
  else if(!strcmp(k,"press_len")) g_press_len=strtoull(v,NULL,10);
  else if(!strcmp(k,"script")) strncpy(g_script,v,1023);
}

int video_has_gl(void){ return 1; }

/* ---------------------------------------------------------------- SDL2 game controllers, loaded dynamically */
typedef void SDLGC;
typedef struct { int bindType; union { int button; int axis; struct { int axis, invert; } hat; } value; } SWRBind;
static struct {
  int (*Init)(u32); int (*SetHint)(const char*, const char*); int (*NumJoysticks)(void); int (*IsGameController)(int);
  SDLGC* (*Open)(int); int (*Attached)(SDLGC*); void (*Close)(SDLGC*); void (*Update)(void); void (*PumpEvents)(void);
  u8 (*Button)(SDLGC*, int); i16 (*Axis)(SDLGC*, int); const char* (*Name)(SDLGC*);
  void* (*GetJoystick)(SDLGC*); u8 (*JoyButton)(void*, int); u8 (*Hat)(void*, int); i16 (*JoyAxis)(void*, int);
  SWRBind (*GetBind)(SDLGC*, int);
  int (*NumButtons)(void*); int (*NumAxes)(void*); int (*NumHats)(void*); const char* (*Mapping)(SDLGC*);
  /* optional (SDL >= 2.0.14): Joy-Con IMU */
  int (*HasSensor)(SDLGC*, int); int (*SetSensorEnabled)(SDLGC*, int, int); int (*GetSensorData)(SDLGC*, int, float*, int);
  int (*PowerLevel)(void*); /* SDL_JoystickCurrentPowerLevel */
} sdl;

static SDLGC* g_pad_gc[2]; static int g_pad_idx[2]={-1,-1}; static int g_pad_joycon[2]; static u64 g_pad_scan[2];
static Window padtest_win; static GC padtest_gc; static Font padtest_font; static int padtest_on;
static XImage* f6_jc_img[2];

static void sdl_load(void){
  void* h=dlopen("libSDL2-2.0.so.0",RTLD_NOW|RTLD_LOCAL); if(!h) h=dlopen("libSDL2.so",RTLD_NOW|RTLD_LOCAL);
  if(!h){ LOG("controllers: SDL2 not found (install libsdl2), keyboard only\n"); return; }
  void** f[]={(void**)&sdl.Init,(void**)&sdl.SetHint,(void**)&sdl.NumJoysticks,(void**)&sdl.IsGameController,(void**)&sdl.Open,(void**)&sdl.Attached,
              (void**)&sdl.Close,(void**)&sdl.Update,(void**)&sdl.Button,(void**)&sdl.Axis,(void**)&sdl.Name,
              (void**)&sdl.GetJoystick,(void**)&sdl.JoyButton,(void**)&sdl.Hat,(void**)&sdl.JoyAxis,(void**)&sdl.GetBind,
              (void**)&sdl.NumButtons,(void**)&sdl.NumAxes,(void**)&sdl.NumHats,(void**)&sdl.Mapping,(void**)&sdl.PumpEvents};
  const char* n[]={"SDL_Init","SDL_SetHint","SDL_NumJoysticks","SDL_IsGameController","SDL_GameControllerOpen","SDL_GameControllerGetAttached",
                   "SDL_GameControllerClose","SDL_GameControllerUpdate","SDL_GameControllerGetButton","SDL_GameControllerGetAxis","SDL_GameControllerName",
                   "SDL_GameControllerGetJoystick","SDL_JoystickGetButton","SDL_JoystickGetHat","SDL_JoystickGetAxis","SDL_GameControllerGetBindForButton",
                   "SDL_JoystickNumButtons","SDL_JoystickNumAxes","SDL_JoystickNumHats","SDL_GameControllerMapping","SDL_PumpEvents"};
  for(int i=0;i<21;i++){ *f[i]=dlsym(h,n[i]); if(!*f[i]){ memset(&sdl,0,sizeof sdl); return; } }
  /* sensor API is optional: an older SDL still keeps button/axis support */
  sdl.HasSensor=dlsym(h,"SDL_GameControllerHasSensor");
  sdl.SetSensorEnabled=dlsym(h,"SDL_GameControllerSetSensorEnabled");
  sdl.GetSensorData=dlsym(h,"SDL_GameControllerGetSensorData");
  sdl.PowerLevel=dlsym(h,"SDL_JoystickCurrentPowerLevel");
  /* buttons by position like on windows, also for nintendo controllers that SDL would map by label */
  sdl.SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS","0");
  sdl.SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS","1");
  if(sdl.Init(0x2000 /* SDL_INIT_GAMECONTROLLER */)){ memset(&sdl,0,sizeof sdl); return; }
}

static i32 dz(i32 v){ return (v>-7000 && v<7000)? 0 : v; }

/* SDL shuffles the Joy-Con IMU axes into its PlayStation-like frame and, in the default
   horizontal (mini-gamepad) mode, swaps two more axes. Undo that so the Switch HID state
   sees the controller's own axes: at rest accel becomes (0,0,-1) in g. */
static void sensor_to_switch(float out[3], const float s[3], int left){
  out[0]=-s[0];
  out[1]= left? s[2] : -s[2];
  out[2]=-s[1];
}

/* SDL's evdev backend does not expose the Joy-Con battery, but hid-nintendo publishes the
   five charge levels it decodes from the HID report as a power_supply capacity_level. Product
   0x2006 is the left Joy-Con, 0x2007 the right one. Poll at 1 Hz, sysfs is slow. */
static int battery_sysfs(int pad, int left){
  static u64 next[2]; static int cached[2];
  u64 now=plat_ns(); if(now<next[pad]) return cached[pad];
  next[pad]=now+1000000000ull; cached[pad]=-1;
  char dir[256]; DIR* d=opendir("/sys/bus/hid/drivers/nintendo"); if(!d) return -1;
  struct dirent* de;
  while((de=readdir(d))){
    if(de->d_name[0]=='.') continue;
    snprintf(dir,sizeof dir,"/sys/bus/hid/drivers/nintendo/%s/id/product",de->d_name);
    FILE* f=fopen(dir,"r"); if(!f) continue;
    unsigned prod=0; int ok=fscanf(f,"%x",&prod)==1; fclose(f);
    if(!ok || prod!=(unsigned)(left? 0x2006:0x2007)) continue;
    char ps[256]; snprintf(ps,sizeof ps,"/sys/bus/hid/drivers/nintendo/%s/power_supply",de->d_name);
    DIR* pd=opendir(ps); if(!pd) continue;
    struct dirent* pe;
    while((pe=readdir(pd))){
      if(pe->d_name[0]=='.') continue;
      snprintf(dir,sizeof dir,"/sys/bus/hid/drivers/nintendo/%s/power_supply/%s/capacity_level",de->d_name,pe->d_name);
      FILE* q=fopen(dir,"r"); if(!q) continue;
      char v[64]={0}; if(fgets(v,sizeof v,q)){
        if(!strncmp(v,"Critical",8)) cached[pad]=5;
        else if(!strncmp(v,"Low",3)) cached[pad]=20;
        else if(!strncmp(v,"Normal",6)) cached[pad]=50;
        else if(!strncmp(v,"High",4)) cached[pad]=80;
        else if(!strncmp(v,"Full",4)) cached[pad]=100;
      }
      fclose(q); if(cached[pad]>=0) break;
    }
    closedir(pd); if(cached[pad]>=0) break;
  }
  closedir(d); return cached[pad];
}

/* a semantic SDL button (A, B, L, R, ZL...) can sit on a different raw index on each Joy-Con */
static int raw_btn(SDLGC* g, int button){
  if(!sdl.GetBind) return -1;
  SWRBind k=sdl.GetBind(g,button);
  return k.bindType==1? k.value.button : -1; }

static void pad_poll(int n, u64* b, i32* lx, i32* ly, i32* rx, i32* ry){
  if(!sdl.Init || (n && g_no_pad2)) return;
  SDLGC** gc=&g_pad_gc[n];
  if(*gc && !sdl.Attached(*gc)){ sdl.Close(*gc); *gc=NULL; g_pad_idx[n]=-1;
    g_pads_connected &= ~(n? 2u:1u); g_pad_scan[n]=0; /* rescan immediately, the device may come back with a new index */
    LOG("controllers: pad%d disconnected\n",n+1); }
  if(!*gc){ u64 now=plat_ns(); if(now-g_pad_scan[n]<500000000ull) return; g_pad_scan[n]=now;
    for(int i=0;i<sdl.NumJoysticks();i++){ if(i==g_pad_idx[0] || i==g_pad_idx[1]) continue;
      if(sdl.IsGameController(i)){ *gc=sdl.Open(i); if(*gc){ g_pad_idx[n]=i; break; } } }
    if(!*gc) return;
    g_pads_connected |= n? 2u:1u;
    const char* nm=sdl.Name(*gc);
    g_pad_joycon[n]= (nm && strstr(nm,"Joy-Con"))? 1:0;
    if(nm && strstr(nm,"(L)")) g_pad_left |= 1u<<n;
    else if(nm && strstr(nm,"(R)")) g_pad_left &= ~(1u<<n);
    LOG("controllers: pad%d = %s (%s Joy-Con)\n",n+1,nm? nm:"connected",((g_pad_left>>n)&1)? "left":"right");
    if(sdl.GetJoystick && sdl.NumButtons && sdl.NumAxes && sdl.NumHats && sdl.Mapping){
      void* jj=sdl.GetJoystick(*gc);
      if(jj) LOG("controllers: pad%d raw buttons=%d axes=%d hats=%d mapping=%s\n",n+1,
                 sdl.NumButtons(jj),sdl.NumAxes(jj),sdl.NumHats(jj),sdl.Mapping(*gc)); }
    if(sdl.HasSensor && sdl.SetSensorEnabled){
      int imu=0;
      for(int t=1;t<=2;t++) if(sdl.HasSensor(*gc,t)){ sdl.SetSensorEnabled(*gc,t,1); imu=1; }
      LOG("controllers: pad%d IMU %s\n",n+1,imu? "enabled":"not available");
    }
  }
  SDLGC* g=*gc;
  int lside=(g_pad_left>>n)&1;
  if(lside) g_capture_button=0; else g_home_button=0;
  /* SDL's Y axes point down, the Switch's up */
  i32 x=sdl.Axis(g,0), y=-(i32)sdl.Axis(g,1), x2=sdl.Axis(g,2), y2=-(i32)sdl.Axis(g,3);
  if(y>32767) y=32767; if(y2>32767) y2=32767;
  void* joy= (g_pad_joycon[n] && sdl.GetJoystick)? sdl.GetJoystick(g) : NULL;
  if(joy && sdl.JoyButton){ static u64 jlast[2]; static int jseen[2];
    u64 jb=0; for(int k=0;k<16;k++) if(sdl.JoyButton(joy,k)) jb|=1ull<<k;
    if(!jseen[n] || jb!=jlast[n]){ jseen[n]=1; jlast[n]=jb; LOG("joy: pad%d buttons=%04x\n",n+1,(unsigned)jb); } }
  if(joy && sdl.JoyButton){
    /* Real Switch 1 Joy-Con layout, from hid-nintendo.c and the evdev order measured on Linux.
       SDL's "leftshoulder:b2 / rightshoulder:b4" is an Xbox-shaped fiction: b2 is actually the
       left Joy-Con's SL rail button, while b1 and b3 are its real L and ZL buttons.
       Joy-Con (L): b0 Capture, b1 L, b2 SL, b3 ZL, b4 SR, b5 -, b6 stick,
                    b7 Up, b8 Down, b9 Left, b10 Right (the four D-pad buttons become X/B/A/Y sideways).
       Joy-Con (R): b0 B, b1 A, b2 X, b3 Y, b4 SL, b5 R, b6 SR, b7 ZR, b8 +, b9 Home, b10 stick.
       Held sideways, SL/SR give each Joy-Con its second shoulder pair. */
    u64 rb=0; for(int k=0;k<16;k++) if(sdl.JoyButton(joy,k)) rb|=1ull<<k;
#define RBIT(raw, bit) do{ if(rb&(1ull<<(raw))) *b|=1ull<<(bit); }while(0)
    if(lside){
      if(rb&(1ull<<0)) g_capture_button=1;
      RBIT(1,6); RBIT(2,7); RBIT(3,8); RBIT(4,9);      /* L, SL->R, ZL, SR->ZR */
      /* SL/SR also have their own NpadButton bits. Games that ask for "SL/SR" check those,
         not the sideways shoulder aliases, so report both the side-specific and generic bits. */
      if(rb&(1ull<<2)) *b|=(1ull<<24)|(1ull<<26);      /* LeftSL + generic SL */
      if(rb&(1ull<<4)) *b|=(1ull<<25)|(1ull<<27);      /* LeftSR + generic SR */
      RBIT(5,11); RBIT(6,4);                           /* -, stick click */
      /* The left Joy-Con has directional buttons, not face buttons. Report them as Switch
         D-pad bits: with NpadJoyHoldType_Horizontal the SDK translates them to A/B/X/Y by
         physical position (Down->A, Left->B, Right->X, Up->Y). Sending face bits directly is
         wrong because the SDK does not translate those. */
      RBIT(7,13); RBIT(8,15); RBIT(9,12); RBIT(10,14); /* Up, Down, Left, Right */
    } else {
      if(rb&(1ull<<9)) g_home_button=1;
      RBIT(0,1); RBIT(1,0); RBIT(2,2); RBIT(3,3);      /* B, A, X, Y */
      RBIT(4,6); RBIT(5,7); RBIT(6,8); RBIT(7,9);      /* SL->L, R, SR->ZL, ZR */
      if(rb&(1ull<<4)) *b|=(1ull<<24)|(1ull<<26);      /* RightSL + generic SL */
      if(rb&(1ull<<6)) *b|=(1ull<<25)|(1ull<<27);      /* RightSR + generic SR */
      RBIT(8,10); RBIT(10,5);                          /* +, stick click */
    }
#undef RBIT
  } else {
    /* SDL names buttons by Xbox position: A bottom, B right, X left, Y top */
    static const struct { int sdl, bit; } m[]={{1,0},{0,1},{3,2},{2,3},{7,4},{8,5},{9,6},{10,7},{6,10},{4,11},{13,12},{11,13},{14,14},{12,15}};
    for(unsigned i=0;i<sizeof m/sizeof m[0];i++) if(sdl.Button(g,m[i].sdl)) *b|=1ull<<m[i].bit;
    if(sdl.Button(g,5)){ if(lside) g_capture_button=1; else g_home_button=1; }
    if(sdl.Axis(g,4)>7700) *b|=1ull<<8; if(sdl.Axis(g,5)>7700) *b|=1ull<<9;
  }
  /* a single Joy-Con (R) reports its stick as the right stick, the (L) as the left one */
  if((g_pad_left>>n)&1){ if(!*lx && !*ly){ *lx=dz(x); *ly=dz(y); } if(!*rx && !*ry){ *rx=dz(x2); *ry=dz(y2); } }
  else { if(!*rx && !*ry){ *rx=dz(x); *ry=dz(y); } if(!*lx && !*ly){ *lx=dz(x2); *ly=dz(y2); } }
  /* Joy-Con IMU: SDL sensor types 1=accel (m/s^2), 2=gyro (rad/s). With no sensor the
     default accel below still converts to the Switch's at-rest (0,0,-1) g vector. */
  { float gs[3]={0,0,0}, as[3]={0,9.80665f,0};
    if(sdl.GetSensorData){ sdl.GetSensorData(g,2,gs,3); sdl.GetSensorData(g,1,as,3); }
    sensor_to_switch(g_pad[n].gyro,gs,lside);
    float ag[3]; sensor_to_switch(ag,as,lside);
    for(int k=0;k<3;k++) g_pad[n].accel[k]=ag[k]/9.80665f;
    for(int k=0;k<3;k++){
      g_pad[n].angle[k]+=g_pad[n].gyro[k]/60.f;
      while(g_pad[n].angle[k]>3.14159f) g_pad[n].angle[k]-=6.28318f;
      while(g_pad[n].angle[k]<-3.14159f) g_pad[n].angle[k]+=6.28318f;
    }
    if(padtest_on){ static float lgg[2][3], laa[2][3]; static int gseen;
      int ch=!gseen;
      for(int k=0;k<3;k++){ float d=g_pad[n].gyro[k]-lgg[n][k], e=g_pad[n].accel[k]-laa[n][k];
        if(d>0.02f || d<-0.02f || e>0.02f || e<-0.02f) ch=1; }
      if(ch){ gseen=1; memcpy(lgg[n],g_pad[n].gyro,sizeof lgg[n]); memcpy(laa[n],g_pad[n].accel,sizeof laa[n]);
        LOG("sensor: pad%d gyro=%0.3f,%0.3f,%0.3f accel=%0.3f,%0.3f,%0.3f\n",n+1,
            g_pad[n].gyro[0],g_pad[n].gyro[1],g_pad[n].gyro[2],
            g_pad[n].accel[0],g_pad[n].accel[1],g_pad[n].accel[2]); } }
  }
  if(padtest_on){ static u64 hlast[2]; static int hseen[2];
    if(!hseen[n] || *b!=hlast[n]){ hseen[n]=1; hlast[n]=*b;
      LOG("hid: pad%d buttons=%016llx SL=%d SR=%d\n",n+1,(unsigned long long)*b,
          !!(*b&((1ull<<24)|(1ull<<26))),!!(*b&((1ull<<25)|(1ull<<27)))); } }
  /* battery level for the F6 indicator: SDL levels -1 unknown, 0 empty, 1 low, 2 medium, 3 full, 4 wired */
  g_pad[n].battery=-1;
  if(sdl.PowerLevel){ void* jj=joy? joy : (sdl.GetJoystick? sdl.GetJoystick(g):NULL);
    if(jj){ int lv=sdl.PowerLevel(jj);
      if(lv==0) g_pad[n].battery=5; else if(lv==1) g_pad[n].battery=20;
      else if(lv==2) g_pad[n].battery=70; else if(lv==3) g_pad[n].battery=100;
      else if(lv==4) g_pad[n].battery=101; /* powered over USB, no battery gauge */ } }
  if(g_pad[n].battery<0 || g_pad[n].battery<101){ /* evdev reports UNKNOWN: read hid-nintendo's five-level gauge */
    int sb=battery_sysfs(n,lside); if(sb>=0) g_pad[n].battery=sb; }
  /* while the F6 window is open, log every change in the raw SDL report */
  if(padtest_on){ static u64 lb[2]; static i32 la[2][6]; static int init;
    u64 rb=0; i32 ra[6]; for(int k=0;k<16;k++) if(sdl.Button(g,k)) rb|=1ull<<k; for(int k=0;k<6;k++) ra[k]=sdl.Axis(g,k);
    u64 jb=0; int jh=-1; i32 ja[4]={0,0,0,0};
    if(joy){ for(int k=0;k<16;k++) if(sdl.JoyButton(joy,k)) jb|=1ull<<k; jh=sdl.Hat(joy,0); for(int k=0;k<4;k++) ja[k]=sdl.JoyAxis(joy,k); }
    if(!init || rb!=lb[n] || memcmp(ra,la[n],sizeof ra)){ init=1; lb[n]=rb; memcpy(la[n],ra,sizeof ra);
      LOG("raw: pad%d SDL buttons=%04x axes=%d,%d,%d,%d,%d,%d | joy buttons=%04x hat=%02x axes=%d,%d,%d,%d\n",
          n+1,(unsigned)rb,ra[0],ra[1],ra[2],ra[3],ra[4],ra[5],(unsigned)jb,jh,ja[0],ja[1],ja[2],ja[3]); } }
}

/* F9: show exactly what SDL reports and what the Switch HID state we send looks like */
static void pad_test_dump(void){
  static const char* bn[]={"A","B","X","Y","StickL","StickR","L","R","ZL","ZR","+","-","Left","Up","Right","Down"};
  static const char* sn[]={"LeftSL","LeftSR","RightSL","RightSR"};
  char t[4096]; size_t n=0;
#define P(...) do{ int k=snprintf(t+n,sizeof t-n,__VA_ARGS__); if(k>0 && (size_t)k<sizeof t-n) n+=(size_t)k; }while(0)
  P("Joy-Con raw report (F9)\n\n");
  for(int i=0;i<2;i++){
    SDLGC* g=g_pad_gc[i];
    P("pad%d: %s [%s Joy-Con] %s\n",i+1,g&&sdl.Name? sdl.Name(g):"not connected",
      ((g_pad_left>>i)&1)? "left":"right", g? "attached":"-");
    if(g){
      P("  SDL buttons:"); for(int b=0;b<16;b++) if(sdl.Button(g,b)) P(" %d",b); P("\n");
      P("  SDL axes:"); for(int a=0;a<6;a++) P(" %d=%d",a,(int)sdl.Axis(g,a)); P("\n");
    }
    P("  Switch: buttons=%016llx  L=(%d,%d) R=(%d,%d)\n  pressed:",
      (unsigned long long)g_pad[i].buttons,g_pad[i].lx,g_pad[i].ly,g_pad[i].rx,g_pad[i].ry);
    int any=0; for(int b=0;b<16;b++) if((g_pad[i].buttons>>b)&1){ P(" %s",bn[b]); any=1; }
    for(int b=24;b<28;b++) if((g_pad[i].buttons>>b)&1){ P(" %s",sn[b-24]); any=1; }
    if(!any) P(" -");
    P("\n  IMU: accel=%0.3f,%0.3f,%0.3f g  gyro=%0.3f,%0.3f,%0.3f rad/s  angle=%0.3f,%0.3f,%0.3f rad\n",
      g_pad[i].accel[0],g_pad[i].accel[1],g_pad[i].accel[2],
      g_pad[i].gyro[0],g_pad[i].gyro[1],g_pad[i].gyro[2],
      g_pad[i].angle[0],g_pad[i].angle[1],g_pad[i].angle[2]);
    int bt=g_pad[i].battery;
    P("  Battery: %s\n\n", bt<0? "unknown" : bt==101? "USB powered" : bt>=100? "full" : bt>=80? "high" : bt>=50? "medium" : bt>=20? "low" : "empty");
  }
  P("System buttons: capture=%u home=%u\n\n",g_capture_button?1:0,g_home_button?1:0);
  P("F9 = fresh snapshot. The log has the same dump.");
#undef P
  LOG("%s\n",t);
  plat_message(t,0,0);
}

/* The two F6 Joy-Con pictures are cropped from Nintendo_Switch_Joy-Con_illustration.svg
   (public domain) and compiled into the runtime as PNGs. A small decoder keeps the test
   window self-contained; only 8-bit non-interlaced RGB PNGs are needed. */
static u32 f6_be32(const unsigned char* p){ return ((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|p[3]; }

static int f6_paeth(int a, int b, int c){
  int p=a+b-c, pa=p>a? p-a : a-p, pb=p>b? p-b : b-p, pc=p>c? p-c : c-p;
  return pa<=pb && pa<=pc? a : pb<=pc? b : c;
}

static unsigned char* f6_png_decode(const unsigned char* png, u32 len, int* ow, int* oh){
  if(len<33 || memcmp(png,"\x89PNG\r\n\x1a\n",8)) return NULL;
  u32 off=8, iw=0, ih=0; int depth=0, ctype=0, interlace=0, idat_cap=len, idat_len=0;
  unsigned char* idat=malloc(idat_cap);
  if(!idat) return NULL;
  while(off+12<=len){
    u32 n=f6_be32(png+off); const unsigned char* type=png+off+4; const unsigned char* data=png+off+8;
    if(n>len-off-12) break;
    if(!memcmp(type,"IHDR",4) && n==13){
      iw=f6_be32(data); ih=f6_be32(data+4); depth=data[8]; ctype=data[9]; interlace=data[12];
    } else if(!memcmp(type,"IDAT",4)){
      memcpy(idat+idat_len,data,n); idat_len+=n;
    } else if(!memcmp(type,"IEND",4)) break;
    off+=12+n;
  }
  if(!iw || !ih || depth!=8 || ctype!=2 || interlace || !idat_len){ free(idat); return NULL; }
  size_t stride=(size_t)iw*3, raw_len=(stride+1)*ih;
  unsigned char* raw=malloc(raw_len); uLongf got=(uLongf)raw_len;
  int ok=raw && uncompress(raw,&got,idat,idat_len)==Z_OK && got==raw_len;
  free(idat);
  if(!ok){ free(raw); return NULL; }
  unsigned char* rgb=malloc(stride*ih);
  if(!rgb){ free(raw); return NULL; }
  for(u32 y=0;y<ih;y++){
    const unsigned char* src=raw+(size_t)y*(stride+1);
    unsigned char* row=rgb+(size_t)y*stride;
    const unsigned char* prev= y? rgb+(size_t)(y-1)*stride : NULL;
    int ft=src[0]; src++;
    for(size_t x=0;x<stride;x++){
      int a= x>=3? row[x-3] : 0, b= prev? prev[x] : 0, c= (prev && x>=3)? prev[x-3] : 0, v=src[x];
      if(ft==1) v+=a; else if(ft==2) v+=b; else if(ft==3) v+=(a+b)>>1; else if(ft==4) v+=f6_paeth(a,b,c);
      else if(ft!=0){ free(raw); free(rgb); return NULL; }
      row[x]=(unsigned char)v;
    }
  }
  free(raw); *ow=(int)iw; *oh=(int)ih; return rgb;
}

static XImage* f6_img_make(const unsigned char* png, u32 len, const char* name){
  int w=0,h=0; unsigned char* rgb=f6_png_decode(png,len,&w,&h);
  if(!rgb){ LOG("F6: %s decode failed\n",name); return NULL; }
  int scr=DefaultScreen(dpy), depth=DefaultDepth(dpy,scr);
  XVisualInfo vi;
  if(depth<24 || !XMatchVisualInfo(dpy,scr,depth,TrueColor,&vi)){
    LOG("F6: %s needs a 24-bit TrueColor visual (depth %d)\n",name,depth); free(rgb); return NULL; }
  int rs=0,gs=0,bs=0; unsigned long m;
  for(m=vi.red_mask;   m && !(m&1); m>>=1) rs++;
  for(m=vi.green_mask; m && !(m&1); m>>=1) gs++;
  for(m=vi.blue_mask;  m && !(m&1); m>>=1) bs++;
  size_t np=(size_t)w*h; char* data=malloc(np*4);
  if(!data){ free(rgb); return NULL; }
  for(size_t i=0;i<np;i++){
    u32 v=((u32)rgb[i*3]<<rs)|((u32)rgb[i*3+1]<<gs)|((u32)rgb[i*3+2]<<bs);
    memcpy(data+i*4,&v,4);
  }
  XImage* img=XCreateImage(dpy,vi.visual,depth,ZPixmap,0,data,w,h,32,0);
  if(!img) free(data);
  free(rgb);
  if(img) LOG("F6: %s %dx%d loaded\n",name,w,h);
  return img;
}

static void f6_jc_load(void){
  if(f6_jc_img[0] && f6_jc_img[1]) return;
  if(!f6_jc_img[0]) f6_jc_img[0]=f6_img_make(f6_joycon_left_png, F6_JOYCON_LEFT_PNG_LEN,  "left Joy-Con");
  if(!f6_jc_img[1]) f6_jc_img[1]=f6_img_make(f6_joycon_right_png,F6_JOYCON_RIGHT_PNG_LEN, "right Joy-Con");
}

/* F6 uses the two Joy-Con front views from the illustration as the panel background.
   The image source is not rotated; a pressed button gets a bright glow on the drawn
   button. Coordinates are relative to the 380x150 panel, measured after scaling. */
typedef struct { int x, y; u64 mask; const char* label; } F6Hot;

/* Buttons visible on the un-rotated source crop. The centres below were measured
   on the generated 380x150 images after scaling/centering the SVG crop; the image
   itself is not rotated. L/R/ZL/ZR are on the far side of the shell, so they keep
   their small indicator circles above the picture. */
static const F6Hot f6_hot_left[]={
  {188,40,  1ull<<4,  "stick"},
  {188,70,  1ull<<13, "Up"},
  {199,81,  1ull<<14, "Right"},
  {188,92,  1ull<<15, "Down"},
  {177,81,  1ull<<12, "Left"},
  {203,16,  1ull<<11, "-"},
  {196,109, 0,        "Capture"},
};
static const F6Hot f6_hot_right[]={
  {190,27,  1ull<<2,  "X"},
  {179,39,  1ull<<3,  "Y"},
  {201,38,  1ull<<0,  "A"},
  {190,49,  1ull<<1,  "B"},
  {190,79,  1ull<<5,  "stick"},
  {175,16,  1ull<<10, "+"},
  {182,107, 0,        "Home"},
};

static void padtest_glow(int ox, int y0, const F6Hot* h){
  int x=ox+h->x, y=y0+h->y;
  XSetForeground(dpy,padtest_gc,0x00ff00); XFillArc(dpy,padtest_win,padtest_gc,x-13,y-13,26,26,0,360*64);
  XSetForeground(dpy,padtest_gc,0xffff00); XFillArc(dpy,padtest_win,padtest_gc,x-9,y-9,18,18,0,360*64);
  XSetForeground(dpy,padtest_gc,0xffffff); XDrawArc(dpy,padtest_win,padtest_gc,x-5,y-5,10,10,0,360*64);
  XDrawString(dpy,padtest_win,padtest_gc,x+14,y+4,h->label,strlen(h->label));
}

static void padtest_shoulder(int x, int y, const char* label, int on){
  XSetForeground(dpy,padtest_gc,on? 0x00ff00 : 0x454545);
  XFillArc(dpy,padtest_win,padtest_gc,x-4,y-4,8,8,0,360*64);
  XSetForeground(dpy,padtest_gc,0xffffff);
  XDrawString(dpy,padtest_win,padtest_gc,x+6,y+4,label,strlen(label));
}

static void padtest_rail_led(int x, int y, int on){
  XSetForeground(dpy,padtest_gc,on? 0x00ff00 : 0x454545);
  XFillRectangle(dpy,padtest_win,padtest_gc,x,y,4,14);
  XSetForeground(dpy,padtest_gc,0xffffff);
  XDrawRectangle(dpy,padtest_win,padtest_gc,x,y,4,14);
}

static void padtest_panel(int ox, int side, int pad){
  u64 b= g_pad[pad].buttons;
  const int y0=120, w=380, h=150;
  XImage* img=f6_jc_img[side? 0:1];
  if(img) XPutImage(dpy,padtest_win,padtest_gc,img,0,0,ox,y0,w,h);
  else { XSetForeground(dpy,padtest_gc,0x2c3440); XFillRectangle(dpy,padtest_win,padtest_gc,ox,y0,w,h); }
  XSetForeground(dpy,padtest_gc,0x808080); XDrawRectangle(dpy,padtest_win,padtest_gc,ox,y0,w,h);
  XSetForeground(dpy,padtest_gc,0xffffff);
  XDrawString(dpy,padtest_win,padtest_gc,ox+10,100,side? "Joy-Con (L) - sideways" : "Joy-Con (R) - sideways",23);
  int connected= pad>=0 && pad<2 && (g_pad_gc[pad] || (g_pads_connected&(1u<<pad)));
  XDrawString(dpy,padtest_win,padtest_gc,ox+10,y0+h+55,pad>=0? (connected? "connected" : "disconnected") : "no pad",pad>=0? 9:6);
  /* the Switch controller-test screen lights the player LED of the Joy-Con under test */
  for(int i=0;i<4;i++){ XSetForeground(dpy,padtest_gc, i==pad? 0x00ff00 : 0x303030);
    XFillRectangle(dpy,padtest_win,padtest_gc,ox+205+i*16,82,10,5);
    XSetForeground(dpy,padtest_gc, i==pad? 0x00ff00 : 0x606060);
    XDrawRectangle(dpy,padtest_win,padtest_gc,ox+205+i*16,82,10,5); }
  XSetForeground(dpy,padtest_gc,0xffffff); XDrawString(dpy,padtest_win,padtest_gc,ox+275,88,"LED",3);
  /* battery: SDL only exposes five coarse levels, so draw a four-segment gauge + the state */
  int bat=g_pad[pad].battery, seg= bat>=100? 4 : bat>=80? 3 : bat>=50? 2 : bat>=20? 1 : 0;
  const char* bl = bat<0? "BAT ?" : bat==101? "BAT USB" : bat>=100? "BAT FULL" : bat>=80? "BAT HIGH" : bat>=50? "BAT MID" : bat>=20? "BAT LOW" : "BAT EMPTY";
  XSetForeground(dpy,padtest_gc,0x808080); XDrawRectangle(dpy,padtest_win,padtest_gc,ox+310,82,62,10);
  for(int i=0;i<4;i++) if(i<seg || bat>=100){ XSetForeground(dpy,padtest_gc,seg<=1? 0xff4040 : seg<=2? 0xffff00 : 0x00ff00);
    XFillRectangle(dpy,padtest_win,padtest_gc,ox+312+i*15,84,12,6); }
  XSetForeground(dpy,padtest_gc,0xffffff); XDrawString(dpy,padtest_win,padtest_gc,ox+310,108,bl,strlen(bl));
  /* small tilt bubble: the dot follows the accelerometer X/Y axes */
  XSetForeground(dpy,padtest_gc,0x808080); XDrawArc(dpy,padtest_win,padtest_gc,ox+2,72,16,16,0,360*64);
  int dx=(int)(g_pad[pad].accel[0]*8.f), dy=(int)(g_pad[pad].accel[1]*8.f);
  if(dx>7)dx=7; if(dx<-7)dx=-7; if(dy>7)dy=7; if(dy<-7)dy=-7;
  XSetForeground(dpy,padtest_gc,0xffff00); XFillArc(dpy,padtest_win,padtest_gc,ox+8+dx,78+dy,5,5,0,360*64);
  XSetForeground(dpy,padtest_gc,0xffffff); XDrawString(dpy,padtest_win,padtest_gc,ox+24,86,"IMU",3);
  /* Top-edge shoulders: L/ZL on the left Joy-Con, R/ZR on the right one. */
  if(side){
    padtest_shoulder(ox+25,y0+35,   "L",  (b>>6)&1);
    padtest_shoulder(ox+25,y0+115,  "ZL", (b>>8)&1);
  } else {
    padtest_shoulder(ox+355,y0+35,  "R",  (b>>7)&1);
    padtest_shoulder(ox+355,y0+115, "ZR", (b>>9)&1);
  }
  /* Rail SL/SR LEDs on both Joy-Cons, mirrored on the blue (L) shell.
     Either side-specific or generic SL/SR NpadButton bit lights them. */
  int sl=((b>>24)&1)||((b>>26)&1), sr=((b>>25)&1)||((b>>27)&1);
  if(side){
    padtest_rail_led(ox+214,y0+31,sl); /* SL, upper right rail */
    padtest_rail_led(ox+216,y0+95,sr); /* SR, lower right rail */
  } else {
    padtest_rail_led(ox+162,y0+31,sr); /* SR, upper left rail */
    padtest_rail_led(ox+160,y0+95,sl); /* SL, lower left rail */
  }
  const F6Hot* hot=side? f6_hot_left : f6_hot_right;
  size_t nh=side? sizeof f6_hot_left/sizeof f6_hot_left[0] : sizeof f6_hot_right/sizeof f6_hot_right[0];
  for(size_t i=0;i<nh;i++) if(b&hot[i].mask) padtest_glow(ox,y0,&hot[i]);
  if(side && g_capture_button){ F6Hot c={196,109,0,"Capture"}; padtest_glow(ox,y0,&c); }
  if(!side && g_home_button){ F6Hot hm={182,107,0,"Home"}; padtest_glow(ox,y0,&hm); }
  /* Live stick dot on top of the drawn stick; click glow is handled as a hotspot. */
  int sx=side? g_pad[pad].lx : g_pad[pad].rx, sy=side? g_pad[pad].ly : g_pad[pad].ry;
  int cx=ox+(side? 188:190), cy=y0+(side? 40:79);
  /* F6 shows the vertical, un-rotated Joy-Con image. On the left Joy-Con the
     live axes came out inverted on both directions, so flip both for display. */
  int sdx= side? sy : -sy;
  int sdy= side? -sx : sx;
  XSetForeground(dpy,padtest_gc,0x808080); XDrawArc(dpy,padtest_win,padtest_gc,cx-10,cy-10,20,20,0,360*64);
  XSetForeground(dpy,padtest_gc,0xffff00); XFillArc(dpy,padtest_win,padtest_gc,cx+sdx/2400-3,cy-sdy/2400-3,6,6,0,360*64);
  XSetForeground(dpy,padtest_gc,0x909090);
  XDrawString(dpy,padtest_win,padtest_gc,ox+10,y0+h+30,"Pressed buttons glow on the Joy-Con picture",43);
  XSetForeground(dpy,padtest_gc,0xffffff);
  char imu[180];
  snprintf(imu,sizeof imu,"IMU gyro %+0.2f,%+0.2f,%+0.2f rad/s  accel %+0.2f,%+0.2f,%+0.2f g",
           g_pad[pad].gyro[0],g_pad[pad].gyro[1],g_pad[pad].gyro[2],
           g_pad[pad].accel[0],g_pad[pad].accel[1],g_pad[pad].accel[2]);
  XDrawString(dpy,padtest_win,padtest_gc,ox+10,y0+h+75,imu,strlen(imu));
}

static void padtest_draw(void){
  if(!padtest_on || !padtest_win) return;
  XSetForeground(dpy,padtest_gc,0x141414); XFillRectangle(dpy,padtest_win,padtest_gc,0,0,900,480);
  /* Map each panel to a pad of the matching side. A missing side points at the
     unused pad index so it reads "disconnected" instead of stealing the other pad. */
  int pL=-1, pR=-1;
  for(int n=0;n<2;n++){
    if(!(g_pad_gc[n] || (g_pads_connected&(1u<<n)))) continue;
    if((g_pad_left>>n)&1){ if(pL<0) pL=n; }
    else { if(pR<0) pR=n; }
  }
  if(pL<0) pL=(pR==0)? 1:0;
  if(pR<0) pR=(pL==0)? 1:0;
  padtest_panel(30,1,pL);
  padtest_panel(450,0,pR);
  XSetForeground(dpy,padtest_gc,0x00ff00); XDrawString(dpy,padtest_win,padtest_gc,400,455,"F6 = close",10);
  XFlush(dpy);
}

static void padtest_toggle(void){
  if(!padtest_on){
    if(!padtest_win){
      int scr=DefaultScreen(dpy);
      padtest_win=XCreateSimpleWindow(dpy,RootWindow(dpy,scr),120,100,900,480,0,0x141414,0x141414);
      XSetWindowAttributes a; memset(&a,0,sizeof a); a.override_redirect=True;
      XChangeWindowAttributes(dpy,padtest_win,CWOverrideRedirect,&a);
      XStoreName(dpy,padtest_win,"SwitchRecomp - Joy-Con test (F6)");
      padtest_gc=XCreateGC(dpy,padtest_win,0,NULL);
      padtest_font=XLoadFont(dpy,"fixed"); if(padtest_font) XSetFont(dpy,padtest_gc,padtest_font);
      f6_jc_load();
    }
    XMapRaised(dpy,padtest_win); padtest_on=1; LOG("Joy-Con test opened (F6 closes it, F9 dumps the raw report)\n");
  } else { XUnmapWindow(dpy,padtest_win); padtest_on=0; LOG("Joy-Con test closed\n"); }
  XFlush(dpy);
}

/* ---------------------------------------------------------------- window */
static void set_fullscreen(int on){
  if(on==g_fullscreen) return;
  XEvent e; memset(&e,0,sizeof e); e.xclient.type=ClientMessage; e.xclient.window=win; e.xclient.message_type=a_state; e.xclient.format=32;
  e.xclient.data.l[0]=on? 1 : 0; e.xclient.data.l[1]=(long)a_fs; e.xclient.data.l[3]=1;
  XSendEvent(dpy,DefaultRootWindow(dpy),False,SubstructureRedirectMask|SubstructureNotifyMask,&e);
  if(on) XDefineCursor(dpy,win,g_blank); else XUndefineCursor(dpy,win);
  XFlush(dpy); g_fullscreen=on; }

static void set_title(const char* t){ XStoreName(dpy,win,t); XFlush(dpy); }

static const char* HELP=
  "SwitchRecomp - controls\n\n"
  "Controller: same as the Switch controller (buttons by position).\n\n"
  "Keyboard:\n"
  "  Arrows = D-Pad     W A S D = Left stick    I J K L = Right stick\n"
  "  X / Space = A    Z = B    C = X    V = Y\n"
  "  Q = L   E = R   1 = ZL   3 = ZR   Enter = +   Backspace = -\n\n"
  "F1 = this help   F3 = screenshot   F4 = FPS limit 60 / unlimited   F5 = diagnostic dump (trace)\n"
  "F6 = Joy-Con test window: press a button and it lights up on the drawing (F6 closes it)\n"
  "F7 = video recording (Windows only)   F9 = raw SDL Joy-Con report dump (log and message)\n"
  "F8 = instant full-resolution screenshot (PNG in the captures folder)\n"
  "F11 / Alt+Enter = fullscreen   Esc = quit";

void video_init(const char* title){
  snprintf(g_title,sizeof g_title,"%s - SwitchRecomp  (F1 help)",title);
  XInitThreads();
  /* let mesa run its own glthread so the driver work isn't on our GPU thread (deck, AMD/intel on linux) */
  if(!getenv("SWR_NO_GLTHREAD")) setenv("mesa_glthread","true",0);
  dpy=XOpenDisplay(NULL); if(!dpy) fatal("No X11 display (DISPLAY is not set). Start the game from a desktop session.");
  int scr=DefaultScreen(dpy);
  static int att[]={GLX_X_RENDERABLE,True,GLX_DRAWABLE_TYPE,GLX_WINDOW_BIT,GLX_RENDER_TYPE,GLX_RGBA_BIT,GLX_RED_SIZE,8,GLX_GREEN_SIZE,8,GLX_BLUE_SIZE,8,GLX_ALPHA_SIZE,8,GLX_DEPTH_SIZE,24,GLX_DOUBLEBUFFER,True,None};
  int n=0; GLXFBConfig* fc=glXChooseFBConfig(dpy,scr,att,&n); if(!fc||!n) fatal("The graphics driver has no OpenGL support for this display (GLX).");
  XVisualInfo* vi=glXGetVisualFromFBConfig(dpy,fc[0]);
  XSetWindowAttributes swa; memset(&swa,0,sizeof swa); swa.colormap=XCreateColormap(dpy,RootWindow(dpy,vi->screen),vi->visual,AllocNone);
  swa.background_pixel=BlackPixel(dpy,scr);
  swa.event_mask=KeyPressMask|KeyReleaseMask|StructureNotifyMask|FocusChangeMask;
  win=XCreateWindow(dpy,RootWindow(dpy,vi->screen),0,0,g_ww,g_wh,0,vi->depth,InputOutput,vi->visual,CWColormap|CWEventMask|CWBackPixel,&swa);
  XStoreName(dpy,win,g_title);
  { XClassHint ch={(char*)"switchrecomp",(char*)"SwitchRecomp"}; XSetClassHint(dpy,win,&ch); }
  wm_delete=XInternAtom(dpy,"WM_DELETE_WINDOW",False); XSetWMProtocols(dpy,win,&wm_delete,1);
  a_state=XInternAtom(dpy,"_NET_WM_STATE",False); a_fs=XInternAtom(dpy,"_NET_WM_STATE_FULLSCREEN",False);
  { static char none[8]; XColor black; memset(&black,0,sizeof black);
    Pixmap p=XCreateBitmapFromData(dpy,win,none,8,8); g_blank=XCreatePixmapCursor(dpy,p,p,&black,&black,0,0); XFreePixmap(dpy,p); }
  /* without this X11 sends a release before every auto-repeated press */
  XkbSetDetectableAutoRepeat(dpy,True,NULL);
  /* start fullscreen: the window manager reads the state when the window is mapped */
  if(g_want_fs){ XChangeProperty(dpy,win,a_state,XA_ATOM,32,PropModeReplace,(unsigned char*)&a_fs,1); XDefineCursor(dpy,win,g_blank); g_fullscreen=1; }
  XMapWindow(dpy,win); XFlush(dpy);
  sdl_load();
  g_start=plat_ns();
  extern void gpu_gl_start(void); gpu_gl_start();
}

/* GPU thread */
static GLXContext ctx, wctxs[3]; static GLXFBConfig wfc; static volatile int g_wnext;

static int xerr_ignore(Display* d, XErrorEvent* e){ (void)d;(void)e; return 0; }

int backend_gl_create(void){
  int scr=DefaultScreen(dpy);
  static int att[]={GLX_X_RENDERABLE,True,GLX_DRAWABLE_TYPE,GLX_WINDOW_BIT,GLX_RENDER_TYPE,GLX_RGBA_BIT,GLX_RED_SIZE,8,GLX_GREEN_SIZE,8,GLX_BLUE_SIZE,8,GLX_ALPHA_SIZE,8,GLX_DOUBLEBUFFER,True,None};
  int n=0; GLXFBConfig* fc=glXChooseFBConfig(dpy,scr,att,&n); if(!fc||!n) return 0;
  typedef GLXContext (*CCA)(Display*,GLXFBConfig,GLXContext,Bool,const int*);
  CCA cca=(CCA)glXGetProcAddressARB((const GLubyte*)"glXCreateContextAttribsARB");
  static const int vers[4][2]={{4,6},{4,5},{4,4},{4,3}};
  int (*old)(Display*,XErrorEvent*)=XSetErrorHandler(xerr_ignore);
  for(int i=0;i<4 && !ctx && cca;i++){ int ca[]={0x2091,vers[i][0],0x2092,vers[i][1],0x9126,0x00000001,None}; ctx=cca(dpy,fc[0],NULL,True,ca); XSync(dpy,False);
    if(ctx){ for(int k=0;k<3;k++) wctxs[k]=cca(dpy,fc[0],ctx,True,ca); XSync(dpy,False); } }
  wfc=fc[0];
  XSetErrorHandler(old);
  if(!ctx){ fatal("The graphics driver does not support OpenGL 4.3.\nUpdate Mesa or the GPU driver."); return 0; }
  glXMakeCurrent(dpy,win,ctx);
  extern int g_opt_vsync;
  typedef void (*SIE)(Display*,GLXDrawable,int); typedef int (*SIM)(unsigned);
  SIE sie=(SIE)glXGetProcAddressARB((const GLubyte*)"glXSwapIntervalEXT"); SIM sim=(SIM)glXGetProcAddressARB((const GLubyte*)"glXSwapIntervalMESA");
  if(sie) sie(dpy,win,g_opt_vsync? 1 : 0); else if(sim) sim(g_opt_vsync? 1 : 0);
  return 1; }

void* backend_gl_proc(const char* n){ return (void*)glXGetProcAddressARB((const GLubyte*)n); }

void backend_gl_swap(void){ glXSwapBuffers(dpy,win); }

/* each compile thread takes the next shared context */
int backend_gl_worker_current(void){
  int k=__atomic_fetch_add(&g_wnext,1,__ATOMIC_ACQ_REL); GLXContext wctx= k<3? wctxs[k] : NULL;
  if(!wctx) return 0; int pa[]={GLX_PBUFFER_WIDTH,4,GLX_PBUFFER_HEIGHT,4,None};
  int (*old)(Display*,XErrorEvent*)=XSetErrorHandler(xerr_ignore); GLXPbuffer pb=glXCreatePbuffer(dpy,wfc,pa); XSync(dpy,False); XSetErrorHandler(old);
  if(pb && glXMakeContextCurrent(dpy,pb,pb,wctx)) return 1;
  return glXMakeContextCurrent(dpy,None,None,wctx)? 1 : 0; }

void backend_window_size(int* w, int* h){ *w=g_ww; *h=g_wh; }

void video_present_rgba(const u32* px, int w, int h, int stride){ extern void gpu_gl_present_cpu(const u32*,int,int,int); gpu_gl_present_cpu(px,w,h,stride); }

/* keys -> HidNpadButton bits, the same layout as on Windows */
static u64 keymap(KeySym k){
  switch(k){ case XK_x: case XK_space: return 1ull<<0; /* A */ case XK_z: return 1ull<<1; /* B */ case XK_c: return 1ull<<2; /* X */ case XK_v: return 1ull<<3; /* Y */
    case XK_q: return 1ull<<6; /* L */ case XK_e: return 1ull<<7; /* R */ case XK_1: return 1ull<<8; /* ZL */ case XK_3: return 1ull<<9; /* ZR */
    case XK_Return: case XK_KP_Enter: return 1ull<<10; /* + */ case XK_BackSpace: return 1ull<<11; /* - */
    case XK_Left: return 1ull<<12; case XK_Up: return 1ull<<13; case XK_Right: return 1ull<<14; case XK_Down: return 1ull<<15;
    /* stick keys, turned into axes later */
    case XK_a: return 1ull<<40; case XK_w: return 1ull<<41; case XK_d: return 1ull<<42; case XK_s: return 1ull<<43;
    case XK_j: return 1ull<<44; case XK_i: return 1ull<<45; case XK_l: return 1ull<<46; case XK_k: return 1ull<<47; }
  return 0; }

/* one-shot keys act on the first press only, not on auto-repeat */
static int key_once(KeySym k, int down){
  static KeySym held[8]; int i;
  for(i=0;i<8;i++) if(held[i]==k) break;
  if(!down){ if(i<8) held[i]=0; return 0; }
  if(i<8) return 0;
  for(i=0;i<8;i++) if(!held[i]){ held[i]=k; break; }
  return 1; }

static void key_down(XKeyEvent* e){
  KeySym k=XLookupKeysym(e,0);
  int once=key_once(k,1);
  if(k==XK_Return && (e->state&Mod1Mask)){ if(once) set_fullscreen(!g_fullscreen); return; }
  switch(k){
    case XK_Escape: g_quit=1; return;
    case XK_F11: if(once) set_fullscreen(!g_fullscreen); return;
    case XK_F1: if(once){ LOG("%s\n",HELP); plat_message(HELP,0,0); } return;
    case XK_F3: if(once) g_shot_req=1; return;
    case XK_F7: if(once) LOG("F7 video recording is only available on Windows\n"); return;
    case XK_F8: if(once){ extern volatile int g_shot8_req; g_shot8_req=1; } return;
    case XK_F5: if(once){ extern void gpu_gl_dump_rts(void); extern void kernel_dump_threads(void); extern __thread FILE* g_log_redirect;
        plat_mkdir("captures"); FILE* f=fopen("captures/threads.txt","w");   /* written next to the trace */
        if(f){ g_log_redirect=f; kernel_dump_threads(); g_log_redirect=NULL; fclose(f); }
        kernel_dump_threads(); gpu_gl_dump_rts(); } return;
    case XK_F6: if(once) padtest_toggle(); return;
    case XK_F9: if(once) pad_test_dump(); return;
    case XK_F4: if(once){ g_opt_fps= g_opt_fps==0? 1 : 0; char t[300]; snprintf(t,sizeof t,"%s  |  FPS limit: %s",g_title,g_opt_fps==0? "unlimited" : "60"); set_title(t);
        extern void ini_set(const char*, const char*); char v[8]; snprintf(v,sizeof v,"%d",g_opt_fps); ini_set("fps_limit",v); } return;
  }
  keys_held|=keymap(k); }

static i32 axis(u64 b, int neg, int pos){ return ((b>>pos)&1? 32767:0) - ((b>>neg)&1? 32767:0); }

void video_poll(void){
  while(XPending(dpy)){ XEvent e; XNextEvent(dpy,&e);
    if(e.type==KeyPress) key_down(&e.xkey);
    else if(e.type==KeyRelease){ KeySym k=XLookupKeysym(&e.xkey,0); key_once(k,0); keys_held&=~keymap(k); }
    else if(e.type==FocusOut) keys_held=0;
    else if(e.type==ConfigureNotify){ g_ww=e.xconfigure.width>0? e.xconfigure.width : 1; g_wh=e.xconfigure.height>0? e.xconfigure.height : 1; }
    else if(e.type==ClientMessage && (Atom)e.xclient.data.l[0]==wm_delete){ LOG("window: closed by the user\n"); g_quit=1; } }
  if(sdl.Init){ /* without SDL_PumpEvents SDL never notices a Joy-Con that is plugged back in */
    if(sdl.PumpEvents) sdl.PumpEvents();
    sdl.Update(); }
  u64 k=keys_held, b=k&0xFFFFull, b2=0;
  i32 lx=axis(k,40,42), ly=axis(k,43,41), rx=axis(k,44,46), ry=axis(k,47,45);
  i32 lx2=0, ly2=0, rx2=0, ry2=0;
  pad_poll(0,&b,&lx,&ly,&rx,&ry);
  pad_poll(1,&b2,&lx2,&ly2,&rx2,&ry2);
  /* stick-as-button bits 16..23 */
  if(lx<-16000) b|=1ull<<16; if(ly>16000) b|=1ull<<17; if(lx>16000) b|=1ull<<18; if(ly<-16000) b|=1ull<<19;
  if(rx<-16000) b|=1ull<<20; if(ry>16000) b|=1ull<<21; if(rx>16000) b|=1ull<<22; if(ry<-16000) b|=1ull<<23;
  if(lx2<-16000) b2|=1ull<<16; if(ly2>16000) b2|=1ull<<17; if(lx2>16000) b2|=1ull<<18; if(ly2<-16000) b2|=1ull<<19;
  if(rx2<-16000) b2|=1ull<<20; if(ry2>16000) b2|=1ull<<21; if(rx2>16000) b2|=1ull<<22; if(ry2<-16000) b2|=1ull<<23;
  /* test input: --press=hex --press_at=ms, or --script=ms:hex,ms:hex,... */
  u64 el=(plat_ns()-g_start)/1000000ull;
  if(g_press && el>=g_press_at && el<g_press_at+g_press_len) b|=g_press;
  if(g_script[0]){ const char* p=g_script; while(*p){ u64 t=strtoull(p,(char**)&p,10); if(*p!=':') break; p++; u64 m=strtoull(p,(char**)&p,16); if(el>=t && el<t+g_press_len) b|=m; if(*p==',') p++; } }
  g_pad[0].buttons=b; g_pad[0].lx=lx; g_pad[0].ly=ly; g_pad[0].rx=rx; g_pad[0].ry=ry;
  g_pad[1].buttons=b2; g_pad[1].lx=lx2; g_pad[1].ly=ly2; g_pad[1].rx=rx2; g_pad[1].ry=ry2;
  { static u64 lb[2]; static int lc[2]; int lim=padtest_on? 1000 : 12; for(int i=0;i<2;i++) if(g_pad[i].buttons!=lb[i] && lc[i]<lim){
    lb[i]=g_pad[i].buttons; lc[i]++;
    LOG("input: pad%d buttons=%016llx sticks=%d,%d,%d,%d\n",i+1,(unsigned long long)g_pad[i].buttons,g_pad[i].lx,g_pad[i].ly,g_pad[i].rx,g_pad[i].ry); } }
  padtest_draw();
}

void frontend_frame(void){
  extern u64 gpu_gl_screenshot(const char* path);
  if(g_shot_req){ g_shot_req=0; char p[300]; time_t now=time(NULL); struct tm t; localtime_r(&now,&t); plat_mkdir("captures");
    snprintf(p,sizeof p,"captures/screenshot_%04d%02d%02d_%02d%02d%02d",t.tm_year+1900,t.tm_mon+1,t.tm_mday,t.tm_hour,t.tm_min,t.tm_sec); gpu_gl_screenshot(p); }
  u64 el=plat_ns()-g_start;
  if((g_maxframes>=0 && g_frames>=g_maxframes) || (g_seconds && el>=(u64)g_seconds*1000000000ull)){
    u64 h=gpu_gl_screenshot(g_shot[0]? g_shot : NULL);
    fprintf(stderr,"\nframes=%d hash=%016llx\n",g_frames,(unsigned long long)h);
    extern void save_hints(void); save_hints(); fflush(NULL); _exit(0); }
}

int backend_glq_ok(void){ return 1; }   /* GL calls go through glq */
