// Samples COP0 EPC from a kernel alarm (~2 kHz) and writes the raw program
// counters to host0:. Unlike pspsdk's gprof support, whose timer credits the
// last function *entered*, this records the instruction being interrupted.
#include <pspkernel.h>
#include <pspthreadman_kernel.h>
#include <pspsysmem_kernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
PSP_MODULE_INFO("pcsampler", 0x1000, 1, 0);
PSP_NO_CREATE_MAIN_THREAD();
#define MAX 65536
static unsigned int *buf; static volatile unsigned int n; static volatile int run;
static int seconds = 10;
static SceUInt handler(void *c){
  unsigned int epc; asm volatile("mfc0 %0,$14":"=r"(epc));
  if(n<MAX) buf[n++]=epc;
  if(!run||n>=MAX) return 0;
  return 487; /* not phase-locked to 1ms/2.5ms activity */
}
static int th(SceSize a, void*p){
  /* argp: module path, then the optional duration in seconds */
  char *arg=p; int len=a?strlen(arg)+1:0; if(len<(int)a){ int v=strtol(arg+len,NULL,10); if(v>0&&v<=30) seconds=v; }
  SceUID m=sceKernelAllocPartitionMemory(1,"pcs",0,MAX*4,0);
  if(m<0){ printf("alloc fail %x\n",m); sceKernelSelfStopUnloadModule(1,0,NULL); return 0;}
  buf=sceKernelGetBlockHeadAddr(m); n=0; run=1;
  SceUID id=sceKernelSetAlarm(1000,handler,NULL);
  sceKernelDelayThread(seconds*1000000); run=0; sceKernelDelayThread(5000); sceKernelCancelAlarm(id);
  SceUID f=sceIoOpen("host0:/build/psp/hwtest/pcs.bin",PSP_O_WRONLY|PSP_O_CREAT|PSP_O_TRUNC,0777);
  sceIoWrite(f,buf,n*4); sceIoClose(f);
  sceKernelFreePartitionMemory(m);
  printf("pcs done %u\n",n);
  sceKernelSelfStopUnloadModule(1,0,NULL); return 0;
}
int module_start(SceSize args, void*argp){
  SceUID t=sceKernelCreateThread("pcs",th,8,0x2000,0,NULL); sceKernelStartThread(t,args,argp); return 0; }
int module_stop(SceSize a, void*p){ return 0; }
