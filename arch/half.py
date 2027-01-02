import sys
f=sys.stdin.buffer;f.readline();w,h=map(int,f.readline().split());f.readline();d=f.read();W,H=w//2,h//2;o=sys.stdout.buffer;o.write(b"P6\n%d %d\n255\n"%(W,H))
for y in range(H):
    r=d[y*2*w*3:(y*2+1)*w*3];b=bytearray(W*3);b[0::3]=r[0::6];b[1::3]=r[1::6];b[2::3]=r[2::6];o.write(b)
