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
$('.film').onclick=()=>playClip('media/tiramisu.mp4','Tiramisu launch film')
function playClip(file,title){
  show(player)
  player.setAttribute('aria-label',title)
  video.setAttribute('aria-label',title)
  if(video.getAttribute('src')!==file)video.src=file
  video.currentTime=0
  video.play().catch(()=>{})
}
all('dialog:not(#expanded)').forEach(d=>{
  $('.close',d).onclick=()=>d.close()
  d.onclose=()=>{if(d===player)video.pause();refresh()}
  d.onclick=e=>{
    const r=d.getBoundingClientRect()
    if(e.clientX<r.left||e.clientX>r.right||e.clientY<r.top||e.clientY>r.bottom)d.close()
  }
})
// The Xbox functions draw at 1440 x 810. Only hardware data is simulated.
// Native code and Canvas device are initialized as the reel approaches.
const catalog=[
  [367520,'Hollow Knight'],[504230,'Celeste'],[1145360,'Hades'],[268910,'Cuphead'],
  [588650,'Dead Cells'],[620,'Portal 2'],[646570,'Slay the Spire'],[413150,'Stardew Valley']
]
const pages=['Home','Library','Appearance']
const captions=[
  'Choose a game on the shelf. Use the arrow keys to browse all eight sample titles.',
  'Select a cover to inspect the game, or switch between All games and USB drives.',
  'Select a row to change its value. Use the left and right arrows to adjust it. Changes stay in this preview.'
]
const defaults={row:0,theme:0,style:0,art:2,level:85,moving:1,startup:1}
const view={...defaults,page:0,selected:0,usb:0}
const labels=['Color theme','Theme background','Background animation','Title background','Background brightness','Motion editor','Play startup animation']
const surface=$('#consoleCanvas'), poster=$('#consoleStill'),caption=$('#caption')
const expand=$('#expand'),theater=$('.theater'),buttons=all('.switch button')
let initialized=false, device=null, rendererReady=false, running=false, sceneFrame=0, output=[], beginning=0,previous=0,clockStart=0
const images=new Map(), pendingImages=new Map()
function artwork(key,src){
  if(images.has(key))return Promise.resolve()
  if(pendingImages.has(key))return pendingImages.get(key)
  const job=new Promise((resolve,reject)=>{
    const image=new Image()
    image.decoding='async'
    image.onload=()=>{images.set(key,image);resolve()}
    image.onerror=reject
    image.src=src
  })
  pendingImages.set(key,job)
  return job
}
function currentImages(){
  const items=[artwork('mark','media/mark.svg')]
  for(const [i,[id]] of catalog.entries()){
    const kinds=i===view.selected?['card','logo','wide']:['card']
    for(const kind of kinds)items.push(artwork(i+'-'+kind,'media/launcher/'+id+'-'+kind+'.webp'))
  }
  return Promise.all(items)
}
function beginPreview(){
  if(initialized)return
  initialized=true
  Promise.all([fetch('media/launcher.wasm').then(response=>{
    if(!response.ok)throw Error('Module unavailable')
    return response.arrayBuffer()
  }).then(bytes=>createDevice(bytes,surface,images)),currentImages()]).then(([instance])=>{
    device=instance
    return currentImages()
  }).then(()=>{
    rendererReady=true;poster.hidden=true;surface.hidden=false
    drawPage(true)
  }).catch(()=>{
    device=null;rendererReady=false;poster.hidden=false;surface.hidden=true
    caption.textContent='Showing stills rendered from the Xbox source. The interactive preview could not load.'
  })
}
function animatePreview(now){
  sceneFrame=0
  if(!rendererReady)return
  const elapsed=paused?1000:now-beginning
  const moving=!paused&&view.moving
  const loop=moving&&(view.page===2||view.art!==2||view.usb)&&![1,2].includes(view.style)
  if(!previous||now-previous>=(elapsed<590?14:41)||elapsed>=590&&!loop){
    previous=now
    device.draw(moving?(now-clockStart)/1000:0,elapsed)
  }
  if(running&&(elapsed<590||loop))sceneFrame=requestAnimationFrame(animatePreview)
}
function visibility(on){
  if(on===running)return
  running=on
  if(on&&rendererReady){previous=0;animatePreview(performance.now())}
  if(!on){cancelAnimationFrame(sceneFrame);sceneFrame=0}
}
function drawPage(reveal=false){
  if(!rendererReady)return
  cancelAnimationFrame(sceneFrame)
  output=device.update(view)
  beginning=performance.now()-(reveal&&running&&!paused?0:1000)
  previous=0;animatePreview(performance.now())
  surface.setAttribute('aria-label',pages[view.page]+' preview. '+(view.page===2?labels[view.row]:view.usb?'USB drives':catalog[view.selected][1])+'. Use arrow keys to navigate.')
}
function showPanel(index,auto=false){
  if(auto&&(theater.classList.contains('big')||surface.matches(':focus-visible')))return
  if(index===view.page)return
  view.page=index;view.usb=0
  screenEl.dataset.view=pages[index].toLowerCase()
  buttons.forEach((b,i)=>b.setAttribute('aria-pressed',String(i===index)))
  if(!rendererReady)poster.src='media/native/'+pages[index]+'.webp'
  caption.textContent=captions[index]
  drawPage(true)
}
buttons.forEach((btn,i)=>btn.onclick=()=>showPanel(i))
let changeID=0
async function choose(i){
  const id=++changeID
  const [game,title]=catalog[i]
  try{
    await Promise.all(['wide','logo'].map(kind=>artwork(i+'-'+kind,'media/launcher/'+game+'-'+kind+'.webp')))
    if(id!==changeID)return
    view.selected=i;view.usb=0;drawPage()
    caption.textContent=title+' · '+captions[view.page]
    if(!paused&&surface.animate)surface.animate([{opacity:.66},{opacity:1}],{duration:260,easing:ease})
  }catch{caption.textContent='Could not load the artwork for '+title+'.'}
}
function adjust(row,delta=1,x=0){
  view.row=row
  switch(row){
    case 0:view.theme=(view.theme+9+delta)%9;break
    case 1:view.style=(view.style+8+delta)%8;break
    case 2:view.moving=1-view.moving;break
    case 3:view.art=(view.art+delta+3)%3;break
    case 4:view.level=x>=1080&&x<=1265?Math.round(50+50*clamp((x-1094)/176)):Math.min(100,Math.max(50,view.level+5*delta));break
    case 5:playClip('media/editor.mp4','Motion editor capture');break
    case 6:view.startup=1-view.startup;break
  }
  drawPage()
  const value=output.find(op=>op.type===1&&op.x>1100&&op.y>=262+row*70&&op.y<332+row*70)
  caption.textContent=labels[row]+(value?' · '+value.data.replace(/[‹›]/g,'').trim():'')+' — '+captions[2]
}
function hardware(){
  caption.textContent='This action runs on Xbox. The preview uses sample games and has no access to your console or files.'
}
function selectAt(x,y){
  if(!rendererReady)return
  const hit=device.pick(x,y)
  if(hit>=100){
    if([100,101,104].includes(hit))showPanel(hit===104?2:hit-100)
    else hardware()
    return
  }
  if(hit>=0&&hit<catalog.length)return choose(hit)
  if(view.page===0){
    if(y>460&&y<525)showPanel(1)
    else if(y>355&&y<434)hardware()
  }else if(view.page===1){
    if(x<383&&y>200&&y<294){
      view.usb=Number(y>=247);caption.textContent=view.usb?'No USB drive is connected to this preview.':captions[1]
      drawPage()
    }else if(y>205)hardware()
  }else if(x>=400&&y>=262&&y<752){
    adjust(Math.floor((y-262)/70),x>=1060&&x<1250?-1:1,x)
  }else if(x<384&&y>=650&&y<=720){
    Object.assign(view,defaults);drawPage();caption.textContent='Preview settings restored.'
  }else if(x<384&&y>175)caption.textContent='This tour includes the Appearance section of Settings.'
}
surface.onclick=e=>{
  const bounds=surface.getBoundingClientRect()
  selectAt((e.clientX-bounds.left)*1440/bounds.width,(e.clientY-bounds.top)*810/bounds.height)
}
surface.onkeydown=e=>{
  if(!rendererReady||!['ArrowRight','ArrowLeft','ArrowUp','ArrowDown','Enter',' '].includes(e.key))return
  e.preventDefault()
  const vertical=e.key==='ArrowUp'||e.key==='ArrowDown', delta=['ArrowLeft','ArrowUp'].includes(e.key)?-1:1
  if(view.page===2){
    if(vertical){view.row=(view.row+delta+7)%7;drawPage();caption.textContent=labels[view.row]+' · Use left or right to adjust.'}
    else adjust(view.row,delta)
  }else if(e.key==='Enter'||e.key===' ')showPanel(view.page?0:1)
  else choose((view.selected+8+delta*(view.page&&vertical?4:1))%8)
}
function enlarge(on){
  if(on){
    $('#expanded').append(theater)
    $('#expanded').showModal()
  }else{
    $('#expanded').close()
    $('#reel').append(theater)
  }
  theater.classList.toggle('big',on)
  expand.textContent=on?'Collapse':'Expand'
  expand.setAttribute('aria-expanded',String(on))
  expand.focus({preventScroll:true})
  refresh()
}
expand.onclick=()=>enlarge(!theater.classList.contains('big'))
$('#expanded').oncancel=e=>{e.preventDefault();enlarge(false)}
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
const art=all('canvas:not(#consoleCanvas)').map(canvas=>({canvas,ctx:canvas.getContext('2d'),w:0,h:0}))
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
  c.scale(.815,.736)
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
const track=$('.strip'), gallery=$('.gallery')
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
  const order=(innerWidth<600?[0,2]:[0,2,1,3]).flatMap(offset=>Array.from({length:15},(_,i)=>i*4+offset))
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
  const vp=stage.offsetHeight-top
  const t=heroP=playing?clamp(scrollY/Math.max(1,range)):0
  const converge=phase(t,0,.39), fly=phase(t,.36,.77)
  const out=phase(t,.02,.26), disappear=phase(t,.58,.82)
  const mobile=narrow.matches
  const x=(mobile?0:-.245*innerWidth)*converge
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
  const p=clamp((-rr.top)/Math.max(1,rr.height-$('.theater').offsetHeight))
  const entering=phase(1-rr.top/innerHeight,.05,1)
  const panel=Math.min(2,Math.floor(p*3))
  if(playing&&panel!==lastPanel){
    lastPanel=panel
    showPanel(panel,true)
  }
  const dip=playing?Math.pow(Math.abs(sin(p*3*Math.PI/2)),10):0
  const intro=paused?0:1-entering
  const big=theater.classList.contains('big')
  visibility(!document.hidden&&!player.open&&!download.open&&(big||rr.top<innerHeight&&rr.bottom>0))
  transform(screenEl,big?'none':'translateY('+(9*intro)+'vh) rotateX('+(24*intro)+'deg) rotateY('+(-18*intro+dip*(p<.5?-10:10))+'deg) scale('+(1-.32*intro-.08*dip)+')')
  const g=gallery.getBoundingClientRect(), progress=clamp((innerHeight-g.top)/(innerHeight+g.height))
  transform(track,'translate3d('+(-progress*(track.offsetWidth-innerWidth))+'px,0,0)')
}

let scrollRef=0
function followScroll(){
  const y=Math.max(0,Math.min(scrollY,root.scrollHeight-innerHeight))
  if(header.classList.contains('expanded')||$('dialog[open]'))return
  if(y<48||y<scrollRef-9){
    header.classList.remove('away')
    scrollRef=y
  }else if(y>scrollRef+14){
    header.classList.toggle('away',y>56)
    scrollRef=y
  }
}
header.addEventListener('focusin',()=>header.classList.remove('away'))
function refresh(){
  followScroll()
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
    a.visible=!(a.canvas.id==='portal'&&clip>=.999)&&r.width>0&&r.top<innerHeight&&r.bottom>0&&(!header.classList.contains('expanded')||a.canvas.id==='menuart')
    moving||=a.visible
  }
  draw()
  cancelAnimationFrame(frame)
  if(moving&&!paused&&!document.hidden&&!$('dialog[open]'))frame=requestAnimationFrame(tick)
}
function draw(){
  const t=paused?0:time
  if(showHero){
    const recede=phase(heroP,0,.42)
    bear.style.transform=paused?'none':'translate3d('+tiltX*8+'px,'+(9*sin(t*1.14)+tiltY*7)+'px,0) rotateY('+tiltX*13+'deg) rotateX('+(-tiltY*10)+'deg) rotate('+(sin(t*.89)*4.5+clip*35)+'deg) scale('+(1+recede*.6-clip*1.52)+')'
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
  if(rendererReady)drawPage()
  if(off)document.getAnimations?.().forEach(a=>{if(Number.isFinite(a.effect?.getComputedTiming().endTime))a.finish()})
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
if('IntersectionObserver' in window){
  const preload=new IntersectionObserver(rows=>{
    if(rows.some(r=>r.isIntersecting)){preload.disconnect();beginPreview()}
  },{rootMargin:'900px'})
  preload.observe(reel)
}else if(typeof fetch==='function')beginPreview()
window.addEventListener('load',()=>{
  setTimeout(prefetch,320)
  if(!paused&&scrollY<4){
    all('h1 span').forEach((el,i)=>enter(el,32,720,90*i))
    enter($('.copy p'),16,640,155);enter($('.hero .actions'),14,650,210)
    if(artEl.animate)artEl.animate([{opacity:.33,scale:'.84',rotate:'-12deg'},{opacity:1,scale:1,rotate:'0deg'}],{duration:1050,easing:ease})
  }
})
document.fonts?.ready.then(resize)
