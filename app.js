const $ = (s, root=document) => root.querySelector(s)
const all = (s, root=document) => [...root.querySelectorAll(s)]
const reduce = matchMedia('(prefers-reduced-motion: reduce)')
const root = document.documentElement, header = $('header')
const motion = $('#motion'), bear = $('#bear'), screenEl = $('.screen')
const video = $('video'), player = $('#player'), download = $('#download')
let paused = reduce.matches, activeStep=0, frame=0, last=0, time=0
let mx=0, my=0, tiltX=0, tiltY=0
const tau = Math.PI*2, {sin,cos} = Math
const ease = 'cubic-bezier(.17,.78,.18,1)'
const clamp = x=>Math.min(1,Math.max(0,x))
function enter(el,y=24,duration=600,delay=0) {
  if(!paused && el.animate) el.animate([{opacity:.1,transform:'translateY('+y+'px)'},{opacity:1,transform:'translateY(0)'}],{duration,delay,easing:ease,fill:'backwards'})
}
function menu(on) {
  header.classList.toggle('expanded',on)
  $('#burger').setAttribute('aria-expanded',String(on))
  $('main').inert=on
  $('footer').inert=on
  if(on) all('nav a').forEach((el,i)=>enter(el,23,450,40*i))
  resize()
}
$('#burger').onclick=()=>menu(!header.classList.contains('expanded'))
all('header a').forEach(a=>a.onclick=()=>menu(false))
addEventListener('keydown',e=>{
  if(e.key==='Escape' && header.classList.contains('expanded')) {menu(false);$('#burger').focus()}
})
matchMedia('(min-width:851px)').addEventListener('change',()=>menu(false))
function show(dialog) {
  dialog.showModal()
  enter(dialog,16,360)
  refresh()
}
all('[data-download]').forEach(a=>a.onclick=e=>{e.preventDefault();show(download)})
$('#download a[href="#setup"]').onclick=()=>download.close()
$('.film').onclick=()=>{
  show(player)
  if(!video.src)video.src='media/tiramisu.mp4'
  video.currentTime=0
  video.play().catch(()=>{})
}
all('dialog').forEach(d=>{
  $('.close',d).onclick=()=>d.close()
  d.onclose=()=>{if(d===player)video.pause();refresh()}
  d.onclick=e=>{
    const r=d.getBoundingClientRect()
    if(e.clientX<r.left||e.clientX>r.right||e.clientY<r.top||e.clientY>r.bottom)d.close()
  }
})
const screens=[
  ['home','Tiramisu home screen','Pick up a recent game from the home screen. Press View and Menu together during play to bring up Tiramisu.'],
  ['library','Game library arranged by title','Browse installed games, filter by drive and launch a title with your controller. The film shows an example library. Check compatibility below.'],
  ['themes','Winter theme in the appearance editor','Choose your colors, adjust the background brightness and tune motion. Save a theme to return to it later.']
]
const games=[
  ['cuphead','Cuphead main menu','Cuphead reached the tutorial, the overworld and Forest Follies gameplay at 1280 × 720.'],
  ['celeste','Celeste title screen','Celeste reached Chapter 1, Forsaken City. The test captured movement, jumps and climbing with audio disabled.'],
  ['raccoin','RACCOIN in play','RACCOIN ran through multiple rounds. The console handled coin physics, score updates and the game interface.'],
  ['gow','God of War forest render','The opening forest rendered across four boots. The test did not reach the menu or playable scenes.']
]
function deck(container,items,img,label) {
  const buttons=all(container+' button')
  buttons.forEach((btn,i)=>btn.onclick=()=>{
    if(btn.getAttribute('aria-pressed')==='true')return
    buttons.forEach(b=>b.setAttribute('aria-pressed',String(b===btn)))
    const [id,alt,text]=items[i]
    label.textContent=text
    img.alt=alt
    img.src='media/'+id+'.webp'
    enter(img,14,480)
  })
}
deck('.switch',screens,$('.screen img'),$('#caption'))
deck('#titles',games,$('figure img'),$('figcaption'))
all('details').forEach(el=>{
  el.addEventListener('toggle',()=>{
    if(el.open){
      enter($('p',el),10,360)
      if(el.closest('#steps')) {
        activeStep=all('#steps details').indexOf(el)
        all('#steps details').forEach(d=>{if(d!==el)d.open=false})
      }
    }
    refresh()
  })
})
// Keep the optical prints sharp without multiplying a phone's pixel count by nine.
const art=all('canvas').map(canvas=>({canvas,ctx:canvas.getContext('2d'),w:0,h:0}))
function resize(){
  for(const a of art){
    const {canvas:c}=a
    const w=c.clientWidth,h=c.clientHeight
    if(!w||!h)continue
    a.w=w;a.h=h
    const dpi=Math.min(devicePixelRatio||1,2,1600/w)
    c.width=Math.round(w*dpi);c.height=Math.round(h*dpi)
    a.ctx.setTransform(dpi,0,0,dpi,0,0)
  }
  refresh()
}
// Offset nested curves with a slowly rotating phase. Outer lines twist further.
function portal(c,w,h,t){
  const n=w<480?22:29
  c.save();c.translate(w*.5,h*.5)
  c.rotate(-.24+.08*sin(t*.33))
  c.scale(1.045,.92)
  for(let k=0;k<n;k++){
    const p=k/(n-1), r=w*(.255+.216*p)
    const phase=t*.64-2.7*p
    c.beginPath()
    for(let j=0;j<192;j++){
      const a=tau*j/192
      const d=r*(1+.075*cos(4*a+phase)+.047*sin(3*a-phase*.86)+.023*cos(7*a+.5*t+2*p))
      const x=d*cos(a)+w*(.027*p*cos(t*.45)+.022*tiltX)
      const y=d*sin(a)+w*(.016*sin(t*.6+p)+.018*tiltY)
      if(j)c.lineTo(x,y);else c.moveTo(x,y)
    }
    c.closePath()
    c.lineWidth=Math.max(.9,w*(.002+.0032*(.5+.5*sin(5.3*p+1.3+t*.53))))
    c.stroke()
  }
  c.restore()
}
function wave(c,w,h,t){
  for(let k=0;k<19;k++){
    c.beginPath()
    for(let i=0;i<=144;i++){
      const p=i/144, y=sin(t+p*(7+activeStep*1.6)+k*.122)*sin(Math.PI*p)
      c.lineTo(p*w,h*(.5+.437*y))
    }
    c.lineWidth=1+.52*cos(k*.3);c.stroke()
  }
}
function square(c,w,h,t){
  c.save();c.translate(w/2,h/2)
  for(let i=0;i<24;i++){
    c.rotate(.076+.055*cos(t*.53+i*.11))
    const s=h*(.71-i*.027)
    c.beginPath()
    if(c.roundRect)c.roundRect(-s/2,-s/2,s,s,.11*s)
    else c.rect(-s/2,-s/2,s,s)
    c.lineWidth=1+h*.007*(1-i/24);c.stroke()
  }
  c.restore()
}
const links=all('nav a'),sections=all('main section')
let current=-1,showHero=false
// Two pinned passages. Progress comes from layout, so keyboard, touch,
// scroll restoration and backwards scrubbing follow the same route.
const stage=$('.stage'), artEl=$('.art'), copy=$('.copy'), iris=$('#iris')
const splash=$('.splash'), orbit=$('#orbit'), rail=$('.rail'), reel=$('#reel')
const track=$('.strip'), gallery=$('.gallery'), tabs=all('.switch button')
const narrow=matchMedia('(max-width:730px)')
let heroP=0, clip=0, playing=false, lastPanel=-1, target=0
const turn=[], base=bear.getAttribute('src')
const smooth=x=>{x=clamp(x);return x*x*(3-2*x)}
const phase=(v,a,b)=>smooth((v-a)/(b-a))
const transform=(el,v)=>{if(el.style.transform!==v)el.style.transform=v}
const opacity=(el,v)=>{el.style.opacity=v.toFixed(3)}
const setPic=src=>{ if(bear.getAttribute('src')!==src)bear.setAttribute('src',src) }
function drawTurn(i){
  target=i
  if(!i||!playing||!turn.length){setPic(base);return}
  for(let d=0;d<9;d++){
    for(const j of [i-d,i+d]){
      const f=turn[(j+60)%60]
      if(f?.naturalWidth){setPic(f.getAttribute('src'));return}
    }
  }
  setPic(base)
}
let loaded=false
function prefetch(){
  if(loaded||!playing||navigator.connection?.saveData||navigator.connection?.effectiveType==='2g')return
  loaded=true
  // Cover the turn with every fourth image first, then fill in between.
  const order=[0,2,1,3].flatMap(offset=>Array.from({length:15},(_,i)=>i*4+offset))
  function next(){
    if(!order.length)return
    const i=order.shift(), f=turn[i]=new Image()
    f.decoding='async';f.fetchPriority='low'
    f.onload=()=>{if(target&&showHero&&!paused)drawTurn(target);next()}
    f.onerror=next
    f.src='media/turn/'+String(i).padStart(2,'0')+'.webp'
  }
  for(let i=0;i<4;i++)next()
}
function score(top){
  const canPin=!paused&&innerHeight>=(narrow.matches?640:600)&&innerWidth>=350
  if(canPin!==playing){
    playing=canPin
    root.classList.toggle('run',canPin)
  }
  const range=sections[0].offsetHeight-stage.offsetHeight
  const vp=stage.offsetHeight
  const t=heroP=playing?clamp(scrollY/Math.max(1,range)):0
  const converge=phase(t,0,.39), fly=phase(t,.36,.77)
  const out=phase(t,.02,.26), disappear=phase(t,.58,.82)
  const mobile=narrow.matches
  const x=(mobile?0:-.24*innerWidth)*converge
  const y=mobile?(vp*.5-artEl.offsetTop-artEl.offsetHeight*.5)*converge:0
  transform(artEl,(mobile?'':'translate(-50%,-50%) ')+ 'translate3d('+x+'px,'+y+'px,0)')
  clip=fly
  transform($('#portal'),'scale('+(1+.26*converge+fly*4)+') rotate('+(converge*45+fly*90)+'deg)')
  transform(iris,'scale('+(fly*(Math.hypot(innerWidth,innerHeight)/Math.max(artEl.clientWidth,1)+.35))+')')
  opacity(orbit,phase(t,.34,.46)*(1-phase(t,.56,.71)))
  transform(orbit,'translate(-50%,-50%) scale('+(.66+.4*converge+.5*fly)+')')
  transform(copy,'translate3d('+(-out*11)+'vw,0,0)')
  opacity(copy,1-out);copy.inert=out>=.99
  all('h1 span').forEach((s,i)=>transform(s,'translateX('+(-out*i*9)+'vw)'))
  opacity(bear,1-disappear)
  drawTurn(Math.round(phase(t,.005,.72)*60)%60)
  const end=phase(t,.73,.94)
  opacity(splash,end)
  transform(splash.firstElementChild,'translate3d('+(-34*(1-end))+'vw,0,0)')
  transform(splash.lastElementChild,'translate3d('+(34*(1-end))+'vw,0,0)')
  rail.classList.toggle('invert',fly>.61)
  transform($('#meter'),'scaleX('+clamp(scrollY/Math.max(1,root.scrollHeight-innerHeight))+')')
  const rr=reel.getBoundingClientRect()
  const p=clamp((top-rr.top)/Math.max(1,rr.height-$('.theater').offsetHeight))
  const entering=phase(1-rr.top/innerHeight,.05,1)
  const panel=Math.min(2,Math.floor(p*3))
  if(playing&&panel!==lastPanel){
    lastPanel=panel
    tabs[panel].click()
  }
  const dip=playing?Math.pow(Math.abs(sin(p*3*Math.PI/2)),10):0
  const intro=paused?0:1-entering
  transform(screenEl,'translateY('+(9*intro)+'vh) rotateX('+(24*intro)+'deg) rotateY('+(-18*intro+dip*(p<.5?-10:10))+'deg) scale('+(1-.32*intro-.08*dip)+')')
  const g=gallery.getBoundingClientRect(), progress=clamp((innerHeight-g.top)/(innerHeight+g.height))
  transform(track,'translate3d('+(-progress*(track.offsetWidth-innerWidth))+'px,0,0)')
}

function refresh(){
  const top=header.offsetHeight
  header.classList.toggle('scrolled',scrollY>2)
  let idx=sections.reduce((a,s,i)=>s.getBoundingClientRect().top<=top+innerHeight*.23?i:a,0)
  if(scrollY+innerHeight>=root.scrollHeight-3)idx=sections.length-1
  if(idx!==current){current=idx;links.forEach((a,i)=>{
    a.classList.toggle('active',idx===i)
    if(i===idx)a.setAttribute('aria-current','location')
    else a.removeAttribute('aria-current')
  })}
  showHero=sections[0].getBoundingClientRect().bottom>0
  score(top)
  let moving=false
  for(const a of art){
    const r=a.canvas.getBoundingClientRect()
    a.visible=r.width>0&&r.top<innerHeight&&r.bottom>0&&(!header.classList.contains('expanded')||a.canvas.id==='menuart')
    moving||=a.visible
  }
  draw()
  cancelAnimationFrame(frame)
  if(moving&&!paused&&!document.hidden&&!$('dialog[open]'))frame=requestAnimationFrame(tick)
}
const paths=Array.from({length:9},()=>{
  const path=document.createElementNS('http://www.w3.org/2000/svg','path')
  $('#cord').append(path);return path
})
function draw(){
  const t=paused?0:time
  if(showHero){
    const recede=phase(heroP,0,.42)
    bear.style.transform=paused?'none':'translate3d('+tiltX*8+'px,'+(9*sin(t*1.14)+tiltY*7)+'px,0) rotateY('+tiltX*13+'deg) rotateX('+(-tiltY*10)+'deg) rotate('+(sin(t*.89)*4.5+clip*35)+'deg) scale('+(1+recede*.6-clip*1.52)+')'
    paths.forEach((path,i)=>{
      const y=17+14*sin(t*1.3+i*.39-.4)
      path.setAttribute('d','M0 17 C32 17 30 '+(y*2-17)+' 55 17 S84 17 110 17')
    })
  }
  for(const {canvas,ctx:c,w,h,visible} of art){
    if(!visible)continue
    c.clearRect(0,0,w,h);c.strokeStyle='#111114'
    if(canvas.id==='portal')portal(c,w,h,t+heroP*6)
    else if(canvas.id==='echo')square(c,w,h,t)
    else wave(c,w,h,t)
  }
}
function tick(now){
  if(now-last>31){
    time+=Math.min(now-last,65)/1000;last=now
    tiltX+=(mx-tiltX)*.105;tiltY+=(my-tiltY)*.105
    draw()
  }
  frame=requestAnimationFrame(tick)
}
function setMotion(off){
  const anchor=sections[current]||sections[0]
  const before=anchor.getBoundingClientRect().top
  const wasPinned=playing

  paused=off;root.classList.toggle('paused',off)
  motion.classList.toggle('still',off)
  const label=off?'Play motion':'Pause motion'
  motion.lastElementChild.textContent=label;motion.setAttribute('aria-label',label)
  if(off)document.getAnimations?.().forEach(a=>a.finish())
  refresh()
  if(playing!==wasPinned&&current>0&&anchor!==sections[0]){
    window.scrollBy({top:anchor.getBoundingClientRect().top-before,behavior:'instant'})
  }else if(off&&anchor===sections[0]&&scrollY>0){
    window.scrollTo({top:0,behavior:'instant'})
  }
  if(!off&&!turn.length&&document.readyState==='complete')prefetch()
}
motion.onclick=()=>setMotion(!paused)
reduce.addEventListener('change',e=>setMotion(e.matches))
addEventListener('pointermove',e=>{mx=2*e.clientX/innerWidth-1;my=2*e.clientY/innerHeight-1},{passive:true})
addEventListener('resize',resize)
document.addEventListener('visibilitychange',refresh)
let pending=false
addEventListener('scroll',()=>{
  if(pending)return
  pending=true;requestAnimationFrame(()=>{pending=false;refresh()})
},{passive:true})
if('IntersectionObserver' in window){
  const observer=new IntersectionObserver(entries=>entries.forEach(e=>{
    if(e.isIntersecting){enter(e.target,32,760);observer.unobserve(e.target)}
  }),{threshold:.1})
  all('.intro,.tech,.gamegrid,.guide,#faq>div,footer .brand').forEach(el=>observer.observe(el))
}
resize();setMotion(paused)
window.addEventListener('load',()=>{
  setTimeout(prefetch,320)
  if(!paused&&scrollY<4){
    all('h1 span').forEach((el,i)=>enter(el,32,720,90*i))
    enter($('.copy p'),16,640,155);enter($('.hero .actions'),14,650,210)
    if(artEl.animate)artEl.animate([{opacity:.33,scale:'.84',rotate:'-12deg'},{opacity:1,scale:1,rotate:'0deg'}],{duration:1050,easing:ease})
  }
})
document.fonts?.ready.then(resize)
