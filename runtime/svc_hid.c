/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the GNU Affero General Public License v3.0, see LICENSE.txt and NOTICE.txt.
   Forks and derived works have to keep the credit to SwitchRecomp by MZ Labs and the startup screen. */
/* hid. games read the shared memory directly, so we fill it in the real layout (17 entry LIFOs) */
#include "rt.h"
#include "hid_layout.h"

KShmem* kshmem_new(u64 size, const char* name);
u8* kshmem_ptr(KShmem* s);
static KShmem* g_hid_shm;
PadState g_pad[2];
volatile u32 g_pads_connected=1;
volatile u32 g_pad_left=1;
volatile u32 g_capture_button=0;
volatile u32 g_home_button=0;
int g_no_pad2;
static u64 g_samp;
static u64 g_hold_type=0;
static u32 g_style_supported=0x7F;
static KEvent* g_style_ev[10];
static void pad_styles_setup(void);

static void lifo_push(u8* lifo, u32 esize, const void* state, u32 ssize, u64 samp){
  /* lifo header: unused, buffer_count, tail, count. entries: {u64 sampling_number; state}. the entry's sampling
     number is the state's one shifted left by one. SDK 20+ readers (nn::hid::GetNpadStates in tomodachi life:
     living the dream) retry until it matches, older SDKs only check that it doesn't change while they copy the
     state */
  u64 cnt=17, tail, count, tag=samp<<1; memcpy(&tail,lifo+0x10,8); memcpy(&count,lifo+0x18,8);
  tail=(tail+1)%cnt; u8* e=lifo+0x20+tail*esize;
  memcpy(e,&tag,8); memcpy(e+8,state,ssize);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  memcpy(lifo+8,&cnt,8); memcpy(lifo+0x10,&tail,8); if(count<16) count++; memcpy(lifo+0x18,&count,8);
}

/* npad index: 0..7 = No1..No8, 8 = Handheld (0x20), 9 = Other (0x10) */
static void npad_setup(u8* base, int idx, u32 style, u32 devtype){
  u8* e=base+HO_HidSharedMemory_npad+idx*HS_HidNpadSharedMemoryEntry;
  memcpy(e+HO_HidNpadInternalState_style_set,&style,4);
  u32 jam=0; memcpy(e+HO_HidNpadInternalState_joy_assignment_mode,&jam,4);
  u32 col[3]={1,0xFF323232u,0xFF0A0A0A}; memcpy(e+HO_HidNpadInternalState_full_key_color,col,12);
  u32 jc[5]={1,0xFF3C3C3Cu,0xFF0A0A0A,0xFF3C3C3Cu,0xFF0A0A0A}; memcpy(e+HO_HidNpadInternalState_joy_color,jc,20);
  memcpy(e+HO_HidNpadInternalState_device_type,&devtype,4);
  u64 props=(1ull<<0)|(1ull<<1)|(1ull<<2)|(1ull<<3)|(1ull<<11)|(1ull<<12); /* charging, powered, dual joy... + abxy + plus/minus */
  memcpy(e+HO_HidNpadInternalState_system_properties,&props,8);
  u32 bat[3]={4,4,4}; memcpy(e+HO_HidNpadInternalState_battery_level,bat,12);
  u32 fattr=0; memcpy(e+HO_HidNpadInternalState_applet_footer_ui_attribute,&fattr,4);
  u8 ftype= idx==8? 4 : 3; e[HO_HidNpadInternalState_applet_footer_ui_type]=ftype;   /* handheld / pro controller */
}

static void pad_state(u8* st, const PadState* p, int left){
  memset(st,0,0x28);
  i32 lx=p->lx, ly=p->ly, rx=p->rx, ry=p->ry;
  /* With NpadJoyHoldType_Horizontal the SDK rotates each Joy-Con's native stick axes into the
     player's frame. The backend already hands us player-frame axes (that is why F6 looks right),
     so undo that rotation here or the game rotates them a second time: down became right. */
  if(g_hold_type==1){
    i32 t=lx; lx= left? ly : -ly; ly= left? -t : t;
    t=rx;     rx= left? ry : -ry; ry= left? -t : t;
  }
  u64 btn=p->buttons;
  /* sticks also set the stick-direction button bits, like hw */
  if(lx<-16000) btn|=1ull<<16; if(ly>16000) btn|=1ull<<17; if(lx>16000) btn|=1ull<<18; if(ly<-16000) btn|=1ull<<19;
  if(rx<-16000) btn|=1ull<<20; if(ry>16000) btn|=1ull<<21; if(rx>16000) btn|=1ull<<22; if(ry<-16000) btn|=1ull<<23;
  memcpy(st+HO_HidNpadCommonState_sampling_number,&g_samp,8);
  memcpy(st+HO_HidNpadCommonState_buttons,&btn,8);
  i32 s4[4]={lx,ly,rx,ry}; memcpy(st+HO_HidNpadCommonState_analog_stick_l,s4,16);
}

/* HidSixAxisSensorState: delta_time, sampling_number, acceleration (g), angular velocity
   (rad/s), angle (rad), a 3x3 direction matrix and attributes. One state per controller. */
static void six_state(const PadState* p, u8* st){
  static const float dir[9]={1,0,0, 0,1,0, 0,0,1};
  memset(st,0,HS_HidSixAxisSensorState);
  memcpy(st,&g_samp,8); memcpy(st+8,&g_samp,8);
  memcpy(st+HO_HidSixAxisSensorState_acceleration,p->accel,12);
  memcpy(st+HO_HidSixAxisSensorState_angular_velocity,p->gyro,12);
  memcpy(st+HO_HidSixAxisSensorState_angle,p->angle,12);
  memcpy(st+HO_HidSixAxisSensorState_direction,dir,sizeof dir);
  u32 attr=1; memcpy(st+HO_HidSixAxisSensorState_attributes,&attr,4);
}

void hid_update(void){
  if(!g_hid_shm) return;
  u8* b=kshmem_ptr(g_hid_shm);
  g_samp++;
  static int last_pad2=-1;
  int pad2=(g_pads_connected>>1)&1;
  if(!g_no_pad2 && pad2!=last_pad2){ last_pad2=pad2; pad_styles_setup(); LOG("hid: player 2 %s (npad No2)\n",pad2? "connected" : "disconnected"); }
  u8 st[0x28], st2[0x28];
  pad_state(st,&g_pad[0],!!((g_pad_left>>0)&1));
  pad_state(st2,&g_pad[1],!!((g_pad_left>>1)&1));
  u32 attr=1; memcpy(st+HO_HidNpadCommonState_attributes,&attr,4);   /* IsConnected */
  attr=pad2 && !g_no_pad2? 1:0; memcpy(st2+HO_HidNpadCommonState_attributes,&attr,4);
  /* No1 = pro / single Joy-Con, No2 = the other Joy-Con, Handheld = attached */
  u8* e0=b+HO_HidSharedMemory_npad;
  u8* e1=b+HO_HidSharedMemory_npad+HS_HidNpadSharedMemoryEntry;
  lifo_push(e0+HO_HidNpadInternalState_full_key_lifo,HS_HidNpadCommonStateAtomicStorage,st,0x28,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_joy_dual_lifo,HS_HidNpadCommonStateAtomicStorage,st,0x28,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_joy_left_lifo,HS_HidNpadCommonStateAtomicStorage,st,0x28,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_joy_right_lifo,HS_HidNpadCommonStateAtomicStorage,st,0x28,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_handheld_lifo,HS_HidNpadCommonStateAtomicStorage,st,0x28,g_samp);
  lifo_push(e1+HO_HidNpadInternalState_full_key_lifo,HS_HidNpadCommonStateAtomicStorage,st2,0x28,g_samp);
  lifo_push(e1+HO_HidNpadInternalState_joy_dual_lifo,HS_HidNpadCommonStateAtomicStorage,st2,0x28,g_samp);
  lifo_push(e1+HO_HidNpadInternalState_joy_left_lifo,HS_HidNpadCommonStateAtomicStorage,st2,0x28,g_samp);
  lifo_push(e1+HO_HidNpadInternalState_joy_right_lifo,HS_HidNpadCommonStateAtomicStorage,st2,0x28,g_samp);
  u8* eh=b+HO_HidSharedMemory_npad+8*HS_HidNpadSharedMemoryEntry;
  lifo_push(eh+HO_HidNpadInternalState_handheld_lifo,HS_HidNpadCommonStateAtomicStorage,st,0x28,g_samp);
  lifo_push(eh+HO_HidNpadInternalState_full_key_lifo,HS_HidNpadCommonStateAtomicStorage,st,0x28,g_samp);
  /* unused npads still need a sampling number, the SDK looks at it */
  u8 z[0x28]; memset(z,0,sizeof z); memcpy(z,&g_samp,8);
  for(int i=2;i<10;i++){ if(i==8) continue; u8* e=b+HO_HidSharedMemory_npad+i*HS_HidNpadSharedMemoryEntry;
    lifo_push(e+HO_HidNpadInternalState_full_key_lifo,HS_HidNpadCommonStateAtomicStorage,z,0x28,g_samp); }
  /* six-axis: one live IMU state per Joy-Con */
  u8 six0[HS_HidSixAxisSensorState], six1[HS_HidSixAxisSensorState];
  six_state(&g_pad[0],six0); six_state(&g_pad[1],six1);
  lifo_push(e0+HO_HidNpadInternalState_full_key_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six0,sizeof six0,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_joy_dual_left_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six0,sizeof six0,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_joy_dual_right_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six0,sizeof six0,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_joy_left_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six0,sizeof six0,g_samp);
  lifo_push(e0+HO_HidNpadInternalState_joy_right_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six0,sizeof six0,g_samp);
  lifo_push(e1+HO_HidNpadInternalState_full_key_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six1,sizeof six1,g_samp);
  lifo_push(e1+HO_HidNpadInternalState_joy_left_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six1,sizeof six1,g_samp);
  lifo_push(e1+HO_HidNpadInternalState_joy_right_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six1,sizeof six1,g_samp);
  lifo_push(eh+HO_HidNpadInternalState_handheld_six_axis_sensor_lifo,HS_HidSixAxisSensorStateAtomicStorage,six0,sizeof six0,g_samp);
  /* touch */
  u8 ts[HS_HidTouchScreenState]; memset(ts,0,sizeof ts); memcpy(ts,&g_samp,8);
  if(g_pad[0].touch){ u32 cnt=1; memcpy(ts+HO_HidTouchScreenState_count,&cnt,4);
    u8* t=ts+HO_HidTouchScreenState_touches; u64 dt=0; memcpy(t,&dt,8); u32 attr2=0, fid=0; memcpy(t+8,&attr2,4); memcpy(t+12,&fid,4);
    u32 xy[4]={(u32)g_pad[0].tx,(u32)g_pad[0].ty,20,20}; memcpy(t+16,xy,16); }
  lifo_push(b+HO_HidSharedMemory_touchscreen+HO_HidTouchScreenSharedMemoryFormat_lifo,HS_HidTouchScreenStateAtomicStorage,ts,sizeof ts,g_samp);
  /* keyboard/mouse/debug pad: only bump the counters */
  u8 kb[HS_HidKeyboardState]; memset(kb,0,sizeof kb); memcpy(kb,&g_samp,8);
  lifo_push(b+HO_HidSharedMemory_keyboard,8+HS_HidKeyboardState,kb,sizeof kb,g_samp);
  u8 ms[HS_HidMouseState]; memset(ms,0,sizeof ms); memcpy(ms,&g_samp,8);
  lifo_push(b+HO_HidSharedMemory_mouse,8+HS_HidMouseState,ms,sizeof ms,g_samp);
  u8 dp[HS_HidDebugPadState]; memset(dp,0,sizeof dp); memcpy(dp,&g_samp,8);
  lifo_push(b+HO_HidSharedMemory_debug_pad,8+HS_HidDebugPadState,dp,sizeof dp,g_samp);
  /* Capture and Home are separate system buttons: a 17-entry ring of {sampling, {sampling, buttons}} */
  u8 cb[0x10], hb[0x10]; memset(cb,0,sizeof cb); memset(hb,0,sizeof hb);
  memcpy(cb,&g_samp,8); memcpy(hb,&g_samp,8);
  u64 cm=g_capture_button? 1:0, hm=g_home_button? 1:0;
  memcpy(cb+8,&cm,8); memcpy(hb+8,&hm,8);
  lifo_push(b+HO_HidSharedMemory_capture_button,0x18,cb,sizeof cb,g_samp);
  lifo_push(b+HO_HidSharedMemory_home_button,0x18,hb,sizeof hb,g_samp);
}

static int hid_applet_res(SvcObj* o, IpcCtx* c){
  if(c->cmd==0){ out_copy_h(c,h_new(&g_hid_shm->o)); return 0; }
  return stub_ok(o,c); }

static int hid_vibration_list(SvcObj* o, IpcCtx* c){ (void)o; (void)c; return 0; }   /* IActiveVibrationDeviceList: 0 ActivateVibrationDevice */

static u64 g_comm_mode=0, g_handheld_mode=0;

static int hid_disp(SvcObj* o, IpcCtx* c){
  if(c->cmd==102 || c->cmd==103 || c->cmd==104){ u64 a=0,s=0; buf_in(c,0,&a,&s);
    char ids[128]; size_t n=0;
    if(a>=AS_BASE) for(u64 o=0;o+4<=s && o<40;o+=4){ int k=snprintf(ids+n,sizeof ids-n,"%u%s",*(const u32*)GP(a+o),o+4<s? ",":""); if(k<=0 || (size_t)k>=sizeof ids-n) break; n+=(size_t)k; }
    LOG("hid: npad-id cmd %u arg=%u size=%llu ids=[%s]\n",c->cmd,in32(c,0),(unsigned long long)s,ids); }
  switch(c->cmd){
    case 0: out_obj(c,svcobj_new("IAppletResource",hid_applet_res,0)); return 0;
    case 40: out_copy_h(c,h_new(&kevent_new("xpad id",0)->o)); return 0;         /* AcquireXpadIdEventHandle */
    case 55: case 59: out64(c,0); return 0;                                        /* GetXpadIds: none */
    case 58: case 62: out_copy_h(c,h_new(&kshmem_new(0x1000,"hid lifo")->o)); return 0;
    case 68: case 82: out8(c,1); return 0;                                         /* IsSixAxisSensorFusionEnabled / AtRest */
    case 69: case 70: case 71: case 72: case 73: case 74: case 75: case 76: case 77: case 78: case 79: case 80: case 81: case 83: case 84: case 85: case 86: case 87: case 88: case 89:
      if(c->cmd==71||c->cmd==73||c->cmd==79||c->cmd==84||c->cmd==86||c->cmd==88){ out32(c,0); out32(c,0); } return 0;
    case 100: g_style_supported=in32(c,0); LOG("hid: supported npad style set %08x\n",g_style_supported); pad_styles_setup(); return 0;                  /* SetSupportedNpadStyleSet */
    case 101: out32(c,g_style_supported); return 0;
    case 106: { u32 id=in32(c,0); int i= id==0x20? 8 : id==0x10? 9 : (int)(id&7);
      if(!g_style_ev[i]){ g_style_ev[i]=kevent_new("npad style",0); kobj_ref(&g_style_ev[i]->o); kevent_signal(g_style_ev[i]); }
      out_copy_h(c,h_new(&g_style_ev[i]->o)); return 0; }
    case 108: { u32 id=in32(c,0); u64 led= id<8? (1ull<<id) : 0; out64(c,led); return 0; }   /* GetPlayerLedPattern */
    case 120: g_hold_type=in64(c,8); LOG("hid: Joy-Con hold type set to %llu\n",(unsigned long long)g_hold_type); return 0;
    case 121: out64(c,g_hold_type); return 0;                                      /* GetNpadJoyHoldType */
    case 127: g_handheld_mode=in64(c,8); return 0;
    case 128: out64(c,g_handheld_mode); return 0;                                  /* GetNpadHandheldActivationMode */
    case 129: out32(c,0); return 0;                                                /* GetNpadFullKeyGripColor... */
    case 133: case 134: case 135: case 136: case 137: case 138: out8(c,0); return 0;
    case 200: { u32 h=in32(c,0); u32 dev=(h>>16)&0xFF; out32(c,1); out32(c,dev==0? 1 : 2); return 0; }  /* GetVibrationDeviceInfo: LRA, left/right */
    case 202: { float v[4]={0.f,160.f,0.f,320.f}; outbytes(c,v,16); return 0; }  /* GetActualVibrationValue */
    case 203: out_obj(c,svcobj_new("IActiveVibrationDeviceList",hid_vibration_list,0)); return 0;
    case 205: case 211: out8(c,1); return 0;                                       /* IsVibrationPermitted / Mounted */
    case 208: out32(c,0); return 0;
    case 400: out8(c,0); return 0;                                                 /* IsUsbFullKeyControllerEnabled */
    case 1000: g_comm_mode=in64(c,8); return 0;
    case 1001: out64(c,g_comm_mode); return 0;
    case 1003: out8(c,0); return 0;
    case 102: case 103: case 104: case 107: case 109: case 122: case 123: case 124: case 125: case 126: case 130: case 131: case 132:
    case 201: case 204: case 206: case 207: case 209: case 210: case 212:
    case 1002: case 1004:
    case 300: case 301: case 302: case 303: case 304: case 305: case 306: case 307: case 308: case 309: case 310: case 311: case 312: case 313: case 314: case 315: case 316: case 317:
    case 60: case 61: case 63: case 64: case 65: case 66: case 67: case 91:
    case 1: case 11: case 21: case 31: case 32: case 51: case 56: return 0;
  }
  return stub_ok(o,c); }

static SvcObj* new_hid(void){ return svcobj_new("hid",hid_disp,0); }

static int hidsys_disp(SvcObj* o, IpcCtx* c){ (void)o; (void)c; return 0; }

static SvcObj* new_hidsys(void){ return svcobj_new("hid:sys",hidsys_disp,0); }

/* each npad gets exactly one style bit: two at once (FullKey|JoyDual) never happens on hw and
   nn::hid::GetVibrationDeviceHandles aborts on it (kirby and the forgotten land at boot). super mario party asks
   for JoyLeft|JoyRight (0x18): the two controllers are one Joy-Con each, not two JoyDual pairs */
static void pad_styles_setup(void){ if(!g_hid_shm) return; u8* b=kshmem_ptr(g_hid_shm);
  u32 s=g_style_supported, zero=0;
  int single=(s&(1u<<3)) && (s&(1u<<4));
  int pad2=(g_pads_connected>>1)&1;
  for(int i=0;i<2;i++){
    u8* e=b+HO_HidSharedMemory_npad+i*HS_HidNpadSharedMemoryEntry;
    if(i==1 && (!pad2 || g_no_pad2)){ memcpy(e+HO_HidNpadInternalState_style_set,&zero,4); memcpy(e+HO_HidNpadInternalState_device_type,&zero,4); }
    else if(single){ int left=!!((g_pad_left>>i)&1); npad_setup(b,i,left? 1u<<3:1u<<4,left? 1u<<4:1u<<5); } /* one Joy-Con, left or right as named by SDL */
    else if((s&1) || !(s&(1u<<2))) npad_setup(b,i,1u<<0,1u<<0);   /* FullKey, device: Pro Controller */
    else npad_setup(b,i,1u<<2,(1u<<4)|(1u<<5));                   /* JoyDual, devices: left + right Joy-Con */
    if(g_style_ev[i]) kevent_signal(g_style_ev[i]);
  }
}

void svc_hid_init(void){
  g_no_pad2=!!getenv("SWR_NO_PAD2");
  g_pads_connected=1;
  g_pad[0].accel[2]=g_pad[1].accel[2]=-1.f; /* gravity down until a backend reports real IMU data */
  g_pad[0].battery=g_pad[1].battery=-1; /* unknown until the backend reads the controller */
  g_hid_shm=kshmem_new(0x40000,"hid"); kobj_ref(&g_hid_shm->o);
  u8* b=kshmem_ptr(g_hid_shm);
  pad_styles_setup();
  npad_setup(b,8,1u<<1,(1u<<2)|(1u<<3));              /* Handheld */
  hid_update(); hid_update();
  svc_register("hid",new_hid); svc_register("hid:sys",new_hidsys);
}
