import socket,sys
sock=sys.argv[1]
cmd=' '.join(sys.argv[2:])
s=socket.socket(socket.AF_UNIX); s.connect(sock)
s.sendall((cmd+'\n').encode())
buf=b''
while True:
    c=s.recv(4096)
    if not c: break
    buf+=c
    sys.stdout.write(c.decode()); sys.stdout.flush()
    if cmd.startswith('enroll_loop'):
        if b'done ' in buf: break
    elif cmd.startswith(('enroll_run', 'identify_run')):
        if b'result ' in buf: break
    elif b'\n' in buf: break
s.close()
