import time, threading, socket, struct, subprocess, json, os, webbrowser, pathlib, http.server, secrets
os.chdir(pathlib.Path(__file__).parent)
state=dict(rows=[],stamp=0,status='等待接收端',active=False)
key=secrets.token_hex(16)
def meters():
 p=subprocess.Popen(['pwsh.exe','-NoProfile','-File','meters.ps1'],stdout=subprocess.PIPE,encoding='utf8')
 prev={}
 for line in p.stdout:
  try: rows=json.loads(line)
  except ValueError: continue
  t=time.monotonic()
  for r in rows:
   last=prev.get(r['name'])
   prev[r['name']]=(t,r.copy())
   for k in ('tx','rx'):
    r[k]=round(max(0,r[k]-last[1][k])/(t-last[0])/1e6,2) if last and last[1]['up'] and r['up'] else 0
  state.update(rows=rows,stamp=time.time())
def status():
 while True:
  try:
   with socket.create_connection((host,9030),1) as c:
    c.sendall(struct.pack('<IB29x',0x5053354D,4))
    with c.makefile('rb') as f:
     ok,n=struct.unpack('<BH',f.read(3))
     if ok!=1 or n>8192:raise ValueError()
     msg=f.read(n).decode()
     if not msg.startswith('receiver ') or len(msg.encode())!=n:raise ValueError()
     state.update(status=msg,active=True)
  except (OSError,ValueError,struct.error):state.update(status='尚未收到接收端状态 · ' + host,active=False)
  time.sleep(5)
class Handler(http.server.BaseHTTPRequestHandler):
 def log_message(self,*args):pass
 def do_GET(self):
  if self.headers.get('Host')!=addr:return self.send_error(403)
  if self.path=='/':data=pathlib.Path('panel.html').read_text(encoding='utf-8-sig').replace('KEYHERE',key).encode();kind='text/html'
  elif self.path=='/state':data=json.dumps(state).encode();kind='application/json'
  else:return self.send_error(404)
  self.send_response(200);self.send_header('Content-Type',kind+'; charset=utf-8');self.send_header('Cache-Control','no-store');self.send_header('X-Frame-Options','DENY');self.end_headers();self.wfile.write(data)
 def do_POST(self):
  if self.path!='/sender' or self.headers.get('Origin')!='http://'+addr or self.headers.get('X-Panel')!=key:return self.send_error(403)
  app=pathlib.Path('Prospero-R3.1.exe').resolve()
  os.startfile(str(app),cwd=str(app.parent))
  self.send_response(204);self.end_headers()
if __name__=='__main__':
 import ipaddress
 host=str(ipaddress.IPv4Address(input('请输入 PS5 主机 IPv4 地址 > ').strip()))
 server=http.server.ThreadingHTTPServer(('127.0.0.1',int(os.getenv('PROSPERO_PANEL_PORT','0'))),Handler)
 addr='127.0.0.1:'+str(server.server_port)
 for job in (meters,status):threading.Thread(target=job,daemon=True).start()
 print('http://'+addr,flush=True)
 webbrowser.open('http://'+addr)
 server.serve_forever()





