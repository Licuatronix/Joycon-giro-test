import socket,subprocess,struct,threading,time,random,sys
VER="3.3.4"   # debe coincidir con el archivo scrcpy-server
if len(sys.argv)!=3: sys.exit("uso: python bridge.py paquete_arriba paquete_abajo")
# ancho virtual, alto, dpi, ancho 3DS, alto 3DS
SC=[(800,480,240,400,240),(640,480,200,320,240)]
KEYS={0:96,1:97,2:109,3:108,4:22,5:21,6:19,7:20,8:103,9:102,10:99,11:100,14:104,15:105,28:22,29:21,30:19,31:20}
latest=[None,None]; cond=threading.Condition(); ctl=[None,None]

def adb(*a): subprocess.run(["adb",*a],check=True)
def pump(src,dst):
    while d:=src.recv(65536): dst.write(d); dst.flush()
def frames(i,out):
    buf=b""
    while d:=out.read1(65536):
        buf+=d
        while (e:=buf.find(b"\xff\xd9"))>=0:
            with cond: latest[i]=buf[:e+2]; cond.notify_all()
            buf=buf[e+2:]
def drain(c):
    while c.recv(4096): pass
def run(f,*a): threading.Thread(target=f,args=a,daemon=True).start()
def start(i,app):
    vw,vh,dpi,w,h=SC[i]; scid="%08x"%random.randrange(1,2**31); port=27183+i
    adb("forward",f"tcp:{port}",f"localabstract:scrcpy_{scid}")
    subprocess.Popen(["adb","shell","CLASSPATH=/data/local/tmp/s.jar","app_process","/",
      "com.genymobile.scrcpy.Server",VER,f"scid={scid}","tunnel_forward=true","audio=false",
      "raw_stream=true","clipboard_autosync=false",f"new_display={vw}x{vh}/{dpi}",
      "max_fps=30","video_bit_rate=4000000"])
    time.sleep(3)
    v=socket.create_connection(("127.0.0.1",port)); c=socket.create_connection(("127.0.0.1",port))
    ff=subprocess.Popen(["ffmpeg","-loglevel","error","-probesize","32","-analyzeduration","0",
      "-fflags","nobuffer","-flags","low_delay","-threads","1","-f","h264","-i","-",
      "-vf",f"scale={w}:{h},transpose=1","-fps_mode","passthrough","-pix_fmt","yuvj420p",
      "-q:v","7","-flush_packets","1","-f","mjpeg","-"],stdin=subprocess.PIPE,stdout=subprocess.PIPE)
    run(pump,v,ff.stdin); run(frames,i,ff.stdout); run(drain,c)
    time.sleep(1); n=app.encode()
    c.sendall(struct.pack(">BB",16,len(n))+n); ctl[i]=c

adb("push","scrcpy-server","/data/local/tmp/s.jar")
for i in (0,1): start(i,sys.argv[i+1])
srv=socket.create_server(("0.0.0.0",5000)); print("Listo. Abre la app en la 3DS")
cl,_=srv.accept(); cl.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
credits=threading.Semaphore(2)   # max 2 cuadros en camino: evita acumular delay
def sender():
    turn=0
    while True:
        credits.acquire()
        with cond:
            cond.wait_for(lambda: any(latest))
            i=turn if latest[turn] else 1-turn
            f,latest[i]=latest[i],None; turn=1-i
        cl.sendall(struct.pack("<BI",i,len(f))+f)
run(sender)
held=set(); touching=False; pos=(0,0)
r=cl.makefile("rb")
while len(m:=r.read(9))==9:
    ack,k,x,y=struct.unpack("<BIHH",m)
    if ack: credits.release()
    now={code for b,code in KEYS.items() if k>>b&1}
    for act,codes in ((0,now-held),(1,held-now)):
        for code in codes: ctl[0].sendall(struct.pack(">BBIII",0,act,code,0,0))
    held=now
    t=bool(k>>20&1)
    if t: pos=(x*2,y*2)
    if t or touching:
        act=(2 if touching else 0) if t else 1
        ctl[1].sendall(struct.pack(">BBqiiHHHII",2,act,-2,*pos,640,480,0xffff if t else 0,0,0))
    touching=t
