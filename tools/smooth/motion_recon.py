import numpy as np, sys
from PIL import Image
def load_flow(p):
    d=open(p,'rb').read(); w,h,c,mc=np.frombuffer(d[:16],np.int32)
    a=np.frombuffer(d[16:],np.float32)
    fl=a[:w*h*c].reshape(c,h,w); mk=a[w*h*c:w*h*(c+mc)].reshape(mc,h,w)
    return fl,mk[0]
def pad(img,W,H):
    o=np.zeros((3,H,W),np.float32); h,w=img.shape[:2]; o[:,:h,:w]=img.transpose(2,0,1)/255.0; return o
def warp(img,fx,fy):
    C,H,W=img.shape
    yy,xx=np.mgrid[0:H,0:W].astype(np.float32)
    sx=xx+fx; sy=yy+fy
    x0=np.floor(sx).astype(int); y0=np.floor(sy).astype(int); ax=sx-x0; ay=sy-y0
    x1=x0+1; y1=y0+1
    x0c=np.clip(x0,0,W-1); x1c=np.clip(x1,0,W-1); y0c=np.clip(y0,0,H-1); y1c=np.clip(y1,0,H-1)
    a=img[:,y0c,x0c]; b=img[:,y0c,x1c]; c=img[:,y1c,x0c]; d=img[:,y1c,x1c]
    return a*(1-ax)*(1-ay)+b*ax*(1-ay)+c*(1-ax)*ay+d*ax*ay
def recon(i0,i1,fl,mk):
    H,W=mk.shape
    a=pad(i0,W,H); b=pad(i1,W,H)
    o=warp(a,fl[0],fl[1])*mk + warp(b,fl[2],fl[3])*(1-mk)
    return np.clip(o[:,:200,:320]*255+0.5,0,255).astype(np.uint8).transpose(1,2,0)
if __name__=='__main__':
    D=sys.argv[1]
    i0=np.asarray(Image.open(D+'/00001.png').convert('RGB')); i1=np.asarray(Image.open(D+'/00002.png').convert('RGB'))
    for k in (2,3,4):
        fl,mk=load_flow(f'{D}/{k:08d}.png.flow')
        r=recon(i0,i1,fl,mk); ref=np.asarray(Image.open(f'{D}/{k:08d}.png').convert('RGB'))
        d=np.abs(r.astype(int)-ref.astype(int))
        print(k,'max',d.max(),'mean %.4f'%d.mean(),'pct>1 %.3f'%((d>1).mean()*100), 'flow range %.1f..%.1f'%(fl.min(),fl.max()))
