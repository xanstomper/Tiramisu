
cbuffer Motion : register(b0) {
 float4 clockSize; // time, target width, target height, background ID
 float4 lowColor, highColor;
 float4 surface; // luminance, bloom, deformation, spatial frequency
 float4 inputData; // position, pixel scale, particle count
 float4 flowGrid[48]; // 12 x 8 velocity samples, packed two per vector
};
struct Vertex {float4 position:SV_Position;float2 uv:TEXCOORD0;};
Vertex screenVertex(uint id:SV_VertexID){
 Vertex v; v.uv=float2((id<<1)&2,id&2); v.position=float4(v.uv*float2(2,-2)+float2(-1,1),0,1);return v;
}
float hash(float2 p){float3 q=frac(float3(p.xyx)*float3(.1031,.11369,.13787));q+=dot(q,q.yzx+19.19);return frac((q.x+q.y)*q.z);}
float noise(float2 p){
 float2 i=floor(p),f=frac(p);f=f*f*(3-2*f);
 return lerp(lerp(hash(i),hash(i+float2(1,0)),f.x),lerp(hash(i+float2(0,1)),hash(i+1),f.x),f.y);
}
float ridge(float d,float width){return 1-smoothstep(width,width+max(.0015,fwidth(d)),abs(d));}
float halo(float d,float scale){return exp2(-abs(d)*scale);}
float2 velocity(int2 cell){
 cell=clamp(cell,int2(0,0),int2(11,7)); int i=cell.y*12+cell.x;
 return (i&1)!=0?flowGrid[i/2].zw:flowGrid[i/2].xy;
}
float2 flow(float2 uv){
 float2 q=saturate(uv)*float2(11,7);int2 i=(int2)q;float2 f=frac(q);
 return lerp(lerp(velocity(i),velocity(i+int2(1,0)),f.x),lerp(velocity(i+int2(0,1)),velocity(i+1),f.x),f.y);
}
float4 scene(Vertex v):SV_Target{
 float2 uv=v.uv;
 float aspect=clockSize.y/max(1.,clockSize.z);
 float2 p=(uv-.5)*float2(aspect,1)*2;
 float2 hand=(inputData.xy-.5)*.25;
 float t=clockSize.x, freq=surface.w, amp=surface.z;
 int mode=(int)clockSize.w;
 float3 a=lowColor.rgb,b=highColor.rgb;
 float3 color=float3(.026,.030,.039)+.018*(1-uv.y);
 float light=0, bloom=0, hue=.5;
 p=(p-hand)*freq;
 if(mode==1){ // Sheets of luminous curtains with irregular vertical striation.
   [unroll] for(int j=0;j<3;j++){
     float crest=p.y+.23*j+.32*sin(p.x*1.6+t*.28+j)+amp*.31*noise(float2(p.x*2.7+j,t*.2));
     float curtain=exp2(-max(0.,crest)*7)*smoothstep(-.09,.03,crest);
     color+=lerp(a,b,j*.42)*curtain*(.22+.38*noise(float2(p.x*18+j,t*.3)));
     bloom+=halo(crest,15)*.2;
   }
 }else if(mode==2 || mode==9 || mode==16){
   float2 q=p;
   q.y+=sin(q.x*(mode==16?2.9:1.7)+t*.31)*(.32+amp*.44);
   float fold=sin(q.y*5.2+q.x*1.5+sin(q.x*2.3-t*.32)+amp*sin(q.y*3.4+t*.41));
   float normal=.5+.5*fold;
   if(mode==2){light=.45*pow(normal,3)+.27*pow(normal,22);hue=.18+.3*normal;bloom=.18*pow(normal,38);}
   else if(mode==9){
     color+=(.5+.5*cos(6.28*(normal+q.x*.13+t*.026)+float3(.2,2.3,4.4)))*pow(normal,4)*.46;
     light=.40*pow(normal,18);bloom=.27*pow(normal,46);
   }else{
     float reflection=abs(sin(3*fold+.8*q.x));
     light=.6*pow(reflection,13)+.18*smoothstep(-.1,.1,fold);hue=.15+.65*normal;bloom=.22*pow(reflection,36);
   }
 }else if(mode==3){
   float r=max(.035,length(p));float polar=atan2(p.y,p.x)*11.46;float lane=floor(polar);
   float trail=frac(1/r*.47+t*(.4+hash(float2(lane,1)))+lane*.61);
   light=pow(saturate(1-abs(frac(polar)-.5)*2),12)*smoothstep(.48,.99,trail)*saturate(r*1.4);
   bloom=light*.8;hue=hash(float2(lane,7));
 }else if(mode==4 || mode==8 || mode==17){
   [unroll] for(int j=0;j<8;j++){
     float layer=j/7.;float y=p.y+(layer-.5)*(mode==4?.48:1.3)
       +(.10+.29*amp)*sin(p.x*(1.4+layer)+t*.35+layer*2)
       +.12*sin(p.x*3.1-t*.21+layer*(mode==17?7:2));
     float strand=mode==8?halo(y,10)*.11:ridge(y,mode==4?.0017:.004)*.51;
     color+=lerp(a,b,layer)*strand; bloom+=halo(y,mode==8?9:45)*.047;
   }
 }else if(mode==5){
   float2 q=p-float2(.24*sin(t*.22),.05*cos(t*.19));float angle=atan2(q.y,q.x);
   float d=length(q)-.57-amp*.065*sin(angle*5+t)*sin(angle*3-t*.6);
   light=.72*halo(d,56)+.1*halo(d,5);bloom=.61*halo(d,13);hue=.5+.5*sin(angle+t*.4);
 }else if(mode==6){
   float tick=floor(t*.9), pulse=.16+.65*pow(1-frac(t*.9),3);
   float path=(noise(float2(p.y*4,tick))-.5)*.78+(noise(float2(p.y*16,tick))-.5)*(.08+.19*amp);
   float d=p.x-path;float branch=p.x-path-(p.y+.25)*.64;
   light=pulse*(ridge(d,.003)+step(-.25,p.y)*halo(branch,135)*.55);
   bloom=pulse*halo(d,18);hue=.7;
 }else if(mode==7){
   float2 q=p+flow(uv)*(.3+1.7*amp);
   float dye=.5+.5*sin(q.x*3.6+q.y*4.2+2.5*noise(q*2+t*.12));
   light=pow(dye,3)*.47;hue=noise(q+t*.1);bloom=.22*pow(dye,9);
 }else if(mode==10){
   float row=floor(p.y*30);float stepTime=floor(t*5);
   float signal=hash(float2(row,stepTime));
   float x=p.x+step(.85,signal)*amp*.55;
   float band=pow(.5+.5*sin(x*4+p.y*8-t*.6),16);
   color+=float3(band,pow(.5+.5*sin(x*4+p.y*8-t*.6+.30*signal),16),band*.75)*(.09+.33*signal);
   bloom=band*.17;
 }else if(mode==11 || mode==20){
   bloom=.055*exp2(-dot(p,p)*2); // Points are rendered in a separate instanced pass.
 }else if(mode==12 || mode==19){
   float2 cell=floor(uv*clockSize.yz/inputData.z);
   float2 q=cell*inputData.z/clockSize.yz*freq;
   float n=noise(q*5+float2(t*.16,t*.1));
   if(mode==12){light=pow(n,3)*.9;hue=n;bloom=.12*n;}
   else {float threshold=frac(dot(fmod(cell,4),float2(.5,.25))+floor(fmod(cell.x,4)*.5)*.125);
     light=step(threshold,n)*.35;hue=n;bloom=.09*n;}
 }else if(mode==13){
   float h=p.y+.16;if(h>.014){
     float2 q=float2(p.x/h,(1/h)+t*.65);float2 d=abs(frac(q)-.5);
     float2 grid=1-smoothstep(float2(.005,.005),.012+min(fwidth(q),.2),d);
     light=max(grid.x,grid.y)*smoothstep(.04,.26,h)*.59;
   } bloom=halo(h,16)*.29;
 }else if(mode==14){
   float d1=length(p-float2(.5*sin(.32*t),.54*cos(.29*t)));
   float d2=length(p-float2(.75*cos(.27*t),.42*sin(.33*t)));
   color+=a*exp2(-d1*d1*3)*.43+b*exp2(-d2*d2*4)*.42; bloom=.06*exp2(-d1*d1);
 }else if(mode==15){
   float n=.56*noise(p*2+t*.14)+.29*noise(p*4.1-t*.12)+.15*noise(p*8.3+t*.08);
   light=smoothstep(.26,.82,n)*.41;bloom=pow(n,5)*.4;hue=n;
 }else if(mode==18){
   float slab=p.x*.63+p.y+amp*.21*sin(t*.36+p.y*3);
   color+=float3(halo(slab-.09,9),halo(slab,10),halo(slab+.09,10))*.48;
   light=.26*halo(slab+.19,35);bloom=.25*halo(slab,5);
 }
 color+=lerp(a,b,saturate(hue))*light + b*bloom*surface.y;
 float3 base=float3(.023,.027,.035);
 return float4(saturate(base+(color-base)*surface.x),1);
}
struct Speck{float4 position:SV_Position;float2 local:TEXCOORD0;float seed:TEXCOORD1;};
Speck particle(uint vertex:SV_VertexID,uint instance:SV_InstanceID){
 float seed=hash(float2(instance,3)),s=hash(float2(instance,5));
 float t=clockSize.x;float2 center;
 if(clockSize.w==20){
   float radius=.98*sqrt(s);float angle=seed*6.283+t*(.12+.24/(radius+.2))+radius*3;
   center=.5+float2(cos(angle)*clockSize.z/clockSize.y,sin(angle))*radius*.65;
 }else{center=frac(float2(seed,s)+t*float2(.009,-.012)*(.35+seed));}
 float2 diff=center-inputData.xy;center+=diff*exp2(-dot(diff,diff)*40)*.19*surface.z;
 float2 corner=float2(vertex%2,vertex/2)*2-1;
 Speck o;o.local=corner;o.seed=seed;
 o.position=float4((center+corner*(1+2.2*seed)/clockSize.yz)*float2(2,-2)+float2(-1,1),0,1);return o;
}
float4 pointColor(Speck p):SV_Target{
 float opacity=saturate(1-dot(p.local,p.local))*(.35+.55*p.seed)*surface.x;
 return float4(lerp(lowColor.rgb,highColor.rgb,p.seed)*opacity*(.65+surface.y*.35),1);
}
Texture2D cached:register(t0);SamplerState linearSampler:register(s0);
float4 composite(Vertex v):SV_Target{return cached.Sample(linearSampler,v.uv);}
