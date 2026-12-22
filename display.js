// Canvas device for the Direct2D calls emitted by native/adapter.cpp.
// ui.cpp owns the screen layout, text, art placement and reveal timings.
async function createDevice(bytes,canvas,images){
 const ctx=canvas.getContext('2d'), W=1440,H=810
 const colors=['#f5f5f7','#dfcfc9','#101114','#d8d8de','#afaebe','#1c1e26f7','#2a2d38','#ffffff24','#ffffff61','#ffffff19','#e6dedb40','#35c759','#e5484d','#2b8aff','#f5b700']
 let lib,ops=[],icons=new Map(),state
 function paint(type,x,y,w,h,r,id,v,index,p){
   let data
   if(type===1){
     const code=new Uint32Array(lib.memory.buffer,p)
     data=String.fromCodePoint(...code.slice(0,code.indexOf(0)))
   }else if(type===3&&!icons.has(index)){
     const a=new Uint8Array(lib.memory.buffer,p),path=new Path2D()
     let i=0
     while(a[i]){
       const code=a[i++],pt=()=>a[i++]/10
       if(code===1)path.moveTo(pt(),pt())
       else if(code===2)path.lineTo(pt(),pt())
       else if(code===3)path.bezierCurveTo(pt(),pt(),pt(),pt(),pt(),pt())
       else if(code===4)path.closePath()
       else throw Error('Unknown vector command')
     }
     icons.set(index,path)
   }
   ops.push({type,x,y,w,h,r,id,v,index,data})
 }
 function clock(ptr){
   const d=new Date()
   new Int32Array(lib.memory.buffer,ptr,5).set([d.getHours(),d.getMinutes(),d.getDay(),d.getMonth()+1,d.getDate()])
 }
 // No WASI filesystem or host capabilities. Formatted text uses memory streams.
 const wasi={fd_close:()=>8,fd_seek:()=>8,fd_write:()=>8}
 const mod=await WebAssembly.instantiate(bytes,{display:{paint,clock},wasi_snapshot_preview1:wasi})
 lib=mod.instance.exports
 lib._initialize()
 function update(next){
   state={...next};ops=[]
   const {page,selected,row,usb,theme,style,art,level,moving,startup}=state
   lib.render(page,selected,row,usb,theme,style,art,level,moving,startup)
   const palette=new Float32Array(lib.memory.buffer,lib.palette(theme),21)
   const rgb=(a,alpha=1)=>'rgba('+Array.from(palette.slice(a,a+3),v=>Math.round(v*255)).join(',')+','+alpha+')'
   colors[1]=rgb(0);colors[5]=rgb(12,.97);colors[6]=rgb(15)
   return ops
 }
 function round(x,y,w,h,r){
   ctx.beginPath();ctx.roundRect(x,y,w,h,Math.max(0,r))
 }
 function bitmap(img,x,y,w,h,logo=false){
   if(!img?.width)return
   const ratio=logo?Math.min(w/img.width,h/img.height):Math.max(w/img.width,h/img.height)
   const a=img.width*ratio,b=img.height*ratio
   ctx.drawImage(img,x+(logo?0:(w-a)*.5),y+(logo?h-b:(h-b)*.5),a,b)
 }
 function shade(x,y,w,h,stops,horizontal=false){
   const g=ctx.createLinearGradient(x,y,horizontal?x+w:x,horizontal?y:y+h)
   for(const [i,a] of stops)g.addColorStop(i,'rgba(6,7,12,'+a+')')
   ctx.fillStyle=g;ctx.fillRect(x,y,w,h)
 }
 function background(t){
   const {page,selected,style,level,art,usb}=state
   const hasArt=page!==2&&art!==0&&!usb
   ctx.fillStyle=colors[5].replace('0.97','1');ctx.fillRect(0,0,W,H)
   if(!hasArt||art===1){
     ctx.save()
     ctx.globalAlpha=level/100
     const g=ctx.createLinearGradient(0,0,W,H)
     g.addColorStop(0,colors[6]);g.addColorStop(.6,colors[2]);g.addColorStop(1,colors[6])
     ctx.fillStyle=style===2?colors[2]:g;ctx.fillRect(0,0,W,H)
     ctx.fillStyle=ctx.strokeStyle=colors[1]
     const alpha=.21*level/100
     if([0,3,6].includes(style)){
       ctx.globalAlpha=alpha*.12
       for(let j=0;j<18;j++){
         ctx.beginPath();ctx.moveTo(0,H)
         for(let x=0;x<=W;x+=12){
           const y=435+200*Math.sin(.003*x+t*.54+j*.12)+105*Math.cos(.006*x-t*.38+j*.18)
           ctx.lineTo(x,style===3?y-245:style===6?y+Math.cos(j+x*.015)*95:y)
         }
         ctx.lineTo(W,H);ctx.fill()
       }
     }else if([4,5].includes(style)){
       ctx.globalAlpha=alpha*2
       for(let i=0;i<220;i++){
         ctx.beginPath();ctx.arc((i*127.68+t*5)%W,(H+(i*33.19-t*(3+i%9))%H)%H,style===4?1.4:2+i%3,0,Math.PI*2);ctx.fill()
       }
     }else if(style===7){
       ctx.globalAlpha=alpha;ctx.beginPath()
       for(let j=0;j<26;j++){ctx.moveTo(W/2,250);ctx.lineTo((j-6)*115,H)}
       for(let j=0;j<15;j++){const y=280+((t*28+47*j)%550);ctx.moveTo(0,y);ctx.lineTo(W,y)}
       ctx.stroke()
     }
     ctx.restore()
   }
   if(!hasArt)return
   const h=art===2?H:page===1?356:552
   ctx.save();round(0,0,W,h,0);ctx.clip();bitmap(images.get(selected+'-wide'),0,0,W,h)
   shade(0,0,W,h,[[0,.93],[.22,.73],[.65,.03],[1,.07]],true)
   shade(0,0,W,184,[[0,.94],[.40,.69],[1,0]])
   if(page===1)shade(0,0,W,h,[[0,.65],[.51,.65],[.7,.02],[1,.02]],true)
   shade(0,0,W,h,art===2?[[0,0],[.32,.52],[.65,.70],[1,.94]]:[[0,0],[.64,0],[1,1]])
   ctx.restore()
 }
 function draw(t=0,ms=1000){
   ctx.save();ctx.setTransform(canvas.width/W,0,0,canvas.height/H,0,0)
   background(t)
   for(const {type,x,y,w,h,r,id,v,index,data} of ops){
     const ink=colors[id]
     if(type===0){
       round(x,y,w,h,r)
       if(v){ctx.lineWidth=v;ctx.strokeStyle=ink;ctx.stroke()}
       else{ctx.fillStyle=ink;ctx.fill()}
     }else if(type===1){
       const size=r===19?18:r
       ctx.font=(r>=24?700:r===19||r===13?600:400)+' '+size+'px "Segoe UI",DM,Arial,sans-serif'
       ctx.textAlign=['left','center','right'][index]
       ctx.textBaseline='middle';ctx.fillStyle=ink
       const lines=['']
       if(!v&&h>=2*r){
         for(const word of data.split(' ')){
           const line=lines.at(-1)
           if(ctx.measureText(line+' '+word).width>w&&line)lines.push(word)
           else lines[lines.length-1]=line?line+' '+word:word
         }
       }else lines[0]=data
       lines.forEach((l,i)=>ctx.fillText(l,x+w*index*.5,y+(v?h*.5:r*.65)+r*1.15*i,Math.max(1,w)))
     }else if(type===2){
       ctx.save();round(x,y,w,h,r);ctx.clip()
       bitmap(images.get(index+'-'+['card','wide','logo'][id]),x,y,w,h,id===2)
       ctx.restore()
     }else if(type===3){
       ctx.save();ctx.translate(x,y);ctx.scale(w/24,h/24);ctx.fillStyle=ink;ctx.fill(icons.get(index));ctx.restore()
     }else if(type===4){
       ctx.beginPath();ctx.ellipse(x,y,w,h,0,0,Math.PI*2)
       if(v){ctx.lineWidth=v;ctx.strokeStyle=ink;ctx.stroke()}else{ctx.fillStyle=ink;ctx.fill()}
     }else if(type===5){
       ctx.save();ctx.beginPath();ctx.rect(x,y,w,h);ctx.clip()
     }else if(type===6||type===10)ctx.restore()
     else if(type===7)shade(x,y,w,h,[[0,0],[.25,.6],[.56,.18],[1,.5]])
     else if(type===8){
       ctx.save();ctx.fillStyle=colors[1];ctx.beginPath();ctx.arc(x+w/2,y+w/2,w/2,0,Math.PI*2);ctx.fill()
       if(images.has('mark'))ctx.drawImage(images.get('mark'),x+9,y+9,w-18,w-18)
       ctx.lineWidth=2.8;ctx.strokeStyle=colors[0];ctx.lineCap='round'
       for(let i=0;i<3;i++){ctx.beginPath();ctx.arc(h,r+9,5+i*6,-2.31,-.83);ctx.stroke()}
       ctx.restore()
     }else if(type===9){
       ctx.save()
       const f=Math.max(0,Math.min(1,(ms-index)/(v*1000))),left=(1-f)**4
       ctx.globalAlpha*=1-left;ctx.translate(w+x*left,h+y*left)
       const scale=1-(1-r)*left;ctx.scale(scale,scale);ctx.translate(-w,-h)
     }
   }
   ctx.restore()
 }
 return {update,draw,pick:lib.pick}
}
if(typeof module!=='undefined')module.exports=createDevice
