import sys
from PIL import Image, ImageDraw, ImageFont, ImageFilter, ImageChops
import numpy as np
W,H=1024,448
sub=sys.argv[1]; out=sys.argv[2]
F='/usr/share/fonts/opentype/inter/'
title_font=ImageFont.truetype(F+'InterDisplay-BlackItalic.otf',150)
small_font=ImageFont.truetype(F+'InterDisplay-SemiBold.otf',30)
sub_font=ImageFont.truetype(F+'InterDisplay-Light.otf',40)

def spaced(draw,xy,text,font,spacing,fill=255):
    x,y=xy
    for ch in text:
        draw.text((x,y),ch,font=font,fill=fill)
        x+=draw.textlength(ch,font=font)+spacing
    return x
def spaced_len(text,font,spacing):
    d=ImageDraw.Draw(Image.new('L',(1,1)))
    return sum(d.textlength(c,font=font) for c in text)+spacing*(len(text)-1)

# title mask: "RETRO" big, then "16-BIT VR"
t1='RETRO'; t2='16-BIT'; t3='VR'
mask=Image.new('L',(W,H),0); d=ImageDraw.Draw(mask)
sp=-4
w1=spaced_len(t1,title_font,sp)
x0=(W-w1)/2; ty=40
spaced(d,(x0,ty),t1,title_font,sp)
# second line: "16-BIT" outlined-ish smaller + "VR" solid
mid_font=ImageFont.truetype(F+'InterDisplay-BlackItalic.otf',92)
w2=spaced_len(t2+'  '+t3,mid_font,6)
x=(W-w2)/2; y2=ty+165
x=spaced(d,(x,y2),t2+'  ',mid_font,6)
vrx=x
spaced(d,(x,y2),t3,mid_font,6)
m=np.array(mask).astype(np.float32)/255

ys=np.arange(H)[:,None]/H
# chrome gradient for the first line, warm sunset for the second
top=np.array([200,245,255]); midc=np.array([255,255,255]); low=np.array([255,80,190])
def grad(y0,y1):
    t=np.clip((np.arange(H)[:,None]-y0)/(y1-y0),0,1)[...,None]
    c=np.where(t<0.48, top+(midc-top)*(t/0.48), np.where(t<0.52, np.array([120,60,160]), low+(np.array([255,190,90])-low)*((t-0.52)/0.48)))
    return np.broadcast_to(c,(H,W,3))
col=np.zeros((H,W,3),np.float32)
g1=grad(ty+30,ty+150); g2=grad(y2+22,y2+112)
col[:y2]=g1[:y2]; col[y2:]=g2[y2:]
# VR in hot cyan->magenta
xs=np.arange(W)[None,:]
vrmask=(xs>=vrx-10)&(np.arange(H)[:,None]>=y2)
vrcol=np.stack(np.broadcast_arrays(np.full((H,W),80.0),np.full((H,W),230.0),np.full((H,W),255.0)),-1)
col=np.where(vrmask[...,None],vrcol,col)

# outline / bevel: darker rim
edge=np.array(mask.filter(ImageFilter.MaxFilter(5))).astype(np.float32)/255
rim=np.clip(edge-m,0,1)
# glow
glow_a=np.array(mask.filter(ImageFilter.GaussianBlur(18))).astype(np.float32)/255
glow_b=np.array(mask.filter(ImageFilter.GaussianBlur(6))).astype(np.float32)/255
glowcol=np.array([255,60,200],np.float32)
glowcol2=np.array([90,200,255],np.float32)

# subtitle
smask=Image.new('L',(W,H),0); sd=ImageDraw.Draw(smask)
sw=spaced_len(sub,sub_font,10)
sy=y2+132
spaced(sd,((W-sw)/2,sy),sub,sub_font,10)
lw=150; ly=sy+26
sd.line([((W-sw)/2-lw-24,ly),((W-sw)/2-24,ly)],fill=200,width=2)
sd.line([((W+sw)/2+24,ly),((W+sw)/2+24+lw,ly)],fill=200,width=2)
s=np.array(smask).astype(np.float32)/255
sglow=np.array(smask.filter(ImageFilter.GaussianBlur(5))).astype(np.float32)/255

# composite premultiplied: glows under, rim, text
rgb=np.zeros((H,W,3),np.float32); a=np.zeros((H,W),np.float32)
def over(c,al):
    global rgb,a
    rgb=c*al[...,None]+rgb*(1-al[...,None]); a=al+a*(1-al)
over(np.broadcast_to(glowcol,(H,W,3)),np.clip(glow_a*0.8,0,1))
over(np.broadcast_to(glowcol2,(H,W,3)),np.clip(glow_b*0.45,0,1))
over(np.broadcast_to(np.array([40,10,70],np.float32),(H,W,3)),rim*0.9)
over(col,m)
sshadow=np.array(smask.filter(ImageFilter.GaussianBlur(10))).astype(np.float32)/255
over(np.broadcast_to(np.array([10,5,25],np.float32),(H,W,3)),np.clip(sshadow*1.2,0,0.55))
over(np.broadcast_to(np.array([150,220,255],np.float32),(H,W,3)),np.clip(sglow*0.45,0,1))
over(np.broadcast_to(np.array([235,245,255],np.float32),(H,W,3)),s)
# region marker: row where the subtitle starts (title above)
out_img=np.dstack([np.clip(rgb,0,255),np.clip(a*255,0,255)]).astype(np.uint8)
Image.fromarray(out_img,'RGBA').save(out)
print('split row',int(sy-14))
# preview over dark and over a "room"
bg=Image.new('RGBA',(W,H),(14,14,24,255)); bg.alpha_composite(Image.fromarray(out_img,'RGBA'))
bg.convert('RGB').save(out.replace('.png','_dark.png'))
