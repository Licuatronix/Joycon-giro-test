#include <3ds.h>
#include <turbojpeg.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <poll.h>
#include <malloc.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>

static u8 jpg[1<<18];
static int s;

static int readAll(void *p, int n){
  for(int g=0,r; g<n; g+=r) if((r=recv(s,(u8*)p+g,n-g,0))<=0) return 0;
  return 1;
}
static void sendState(u8 ack){
  u8 m[9]={ack}; u32 k=hidKeysHeld(); touchPosition t; hidTouchRead(&t);
  memcpy(m+1,&k,4); memcpy(m+5,&t.px,2); memcpy(m+7,&t.py,2);
  send(s,m,9,0);
}
int main(void){
  osSetSpeedupEnable(true);
  gfxInitDefault();
  socInit(memalign(0x1000,0x100000),0x100000);
  char ip[32]="";
  SwkbdState kb; swkbdInit(&kb,SWKBD_TYPE_NORMAL,2,31);
  swkbdSetHintText(&kb,"IP del telefono");
  swkbdInputText(&kb,ip,sizeof ip);
  struct sockaddr_in a={0};
  a.sin_family=AF_INET; a.sin_port=htons(5000); a.sin_addr.s_addr=inet_addr(ip);
  s=socket(AF_INET,SOCK_STREAM,0);
  int ok=!connect(s,(struct sockaddr*)&a,sizeof a);
  tjhandle tj=tjInitDecompress();
  u32 last=~0; 
  while(ok && aptMainLoop()){
    hidScanInput();
    u32 k=hidKeysHeld();
    if((k&KEY_START)&&(k&KEY_SELECT)) break;
    if(k!=last || (k&KEY_TOUCH)){ sendState(0); last=k; }
    struct pollfd p={s,POLLIN,0};
    if(poll(&p,1,8)<=0) continue;
    u8 h[5]; u32 n; int w,ht,sub,cs;
    if(!readAll(h,5)) break;
    memcpy(&n,h+1,4);
    if(n>sizeof jpg || !readAll(jpg,n)) break;
    gfxScreen_t sc=h[0]?GFX_BOTTOM:GFX_TOP;
    if(!tjDecompressHeader3(tj,jpg,n,&w,&ht,&sub,&cs) && w==240 && ht==(h[0]?320:400)){
      tjDecompress2(tj,jpg,n,gfxGetFramebuffer(sc,GFX_LEFT,NULL,NULL),240,720,ht,TJPF_BGR,TJFLAG_FASTDCT);
      gfxFlushBuffers(); gfxScreenSwapBuffers(sc,false);
    }
    sendState(1);
  }
  close(s); socExit(); gfxExit();
  return 0;
}
