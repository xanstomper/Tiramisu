// OpenGL 1.1 specification, sections 5.2 (selection) and 5.3 (feedback).
// All access occurs under g_gl_mu. No calls through D3D in either mode.
static constexpr u32 render_mode=0x1c00, feedback_mode=0x1c01, select_mode=0x1c02;
static void gl_finish_hit(wgl_ctx* c) {
    auto& h=c->legacy;
    if (!h.hit) return;
    const u32 n=u32(h.names.size());
    if (!h.overflow && n+3<=h.select_cap-h.used) {
        auto* p=h.selection+h.used;
        *p++=n;
        *p++=h.near_z;
        *p++=h.far_z;
        std::copy(h.names.begin(),h.names.end(),p);
        h.used+=n+3;
        ++h.records;
    } else h.overflow=true;
    h.hit=false;
}
static void gl_feedback_emit(wgl_ctx* c,float x) {
    auto& h=c->legacy;
    if (h.used<h.feedback_cap) h.feedback[h.used++]=x;
    else h.overflow=true;
}
static void gl_legacy_draw(wgl_ctx* c,u32 primitive,const std::vector<gl_ff_vert>& vertices) {
    auto& h=c->legacy;
    const auto transform=mat4_mul(c->proj_stack.back(),c->mv_stack.back());
    auto emit=[&](float x){ gl_feedback_emit(c,x); };
    auto group=[&](size_t start,size_t count, bool close=false) {
        // Transform complete primitives. A crossing primitive needs clipping,
        // never report it as a complete hit with incorrect coordinates.
        struct Point { double v[4]; const gl_ff_vert* src; };
        std::vector<Point> pts;
        for (size_t j=0;j<count;j++) {
            const auto& v=vertices[close && j ? 0 : start+j];
            Point pt{{},&v};
            for (int k=0;k<4;k++) for (int i=0;i<4;i++)
                pt.v[k]+=double(transform.m[i*4+k])*v.pos[i];
            for (double x:pt.v) if (!std::isfinite(x)) return;
            pts.push_back(pt);
        }
        for (int plane=0;plane<6;++plane) {
            auto dist=[&](const Point& p){ return p.v[3]+(plane&1 ? -1 : 1)*p.v[plane/2]; };
            if (std::all_of(pts.begin(),pts.end(),[&](const Point& p){return dist(p)>=0;})) continue;
            if (pts.size()==1) return;
            std::vector<Point> next;
            auto clip=[&](Point l,Point r) {
                double dl=dist(l),dr=dist(r);
                if (dl>=0) next.push_back(l);
                if ((dl<0)!=(dr<0)) {
                    double t=dl/(dl-dr);
                    for (int k=0;k<4;++k) l.v[k]+=t*(r.v[k]-l.v[k]);
                    next.push_back(l);
                }
            };
            if (count==2) {
                clip(pts[0],pts[1]);
                if (dist(pts[1])>=0) next.push_back(pts[1]);
            } else for (size_t j=0;j<pts.size();j++) clip(pts[j],pts[(j+1)%pts.size()]);
            pts.swap(next);
            if (pts.size()<std::min<size_t>(count,3)) return;
        }
        for (const auto& p:pts) if (p.v[3]<=0) return;
        if (h.mode==feedback_mode) {
            emit(count==1 ? 0x701 : count==2 ? ((start && (primitive==2 || primitive==3))?0x702:0x707) : 0x703);
            if (count>2) emit(float(pts.size()));
        }
        for (const auto& p:pts) {
            double w=p.v[3];
            double z=c->rs.depth_min+(p.v[2]/w+1)*.5*(c->rs.depth_max-c->rs.depth_min);
            if (h.mode==select_mode) {
                u32 depth=u32(std::llround(std::clamp(z,0.,1.)*4294967295.));
                h.near_z=h.hit ? std::min(h.near_z,depth) : depth;
                h.far_z=h.hit ? std::max(h.far_z,depth) : depth;
                h.hit=true;
            } else {
                for (int i=0;i<2;i++) emit(float(c->rs.vp[i]+(p.v[i]/w+1)*.5*c->rs.vp[i+2]));
                if (h.type>=0x601) emit(float(z));
                if (h.type==0x604) emit(float(w));
                if (h.type>=0x602) for (float x:p.src->col) emit(x);
                if (h.type>=0x603) for (float x:p.src->tc0) emit(x);
            }
        }
    };
    const size_t n=vertices.size();
    switch (primitive) {
    case 0: for (size_t i=0;i<n;i++) group(i,1); break;
    case 1: for (size_t i=1;i<n;i+=2) group(i-1,2); break;
    case 2: case 3:
        for (size_t i=1;i<n;i++) group(i-1,2);
        if (primitive==2 && n>1) group(n-1,2,true);
        break;
    case 4: case 5: for (size_t i=2;i<n;i+=primitive==4?3:1) group(i-2,3); break;
    case 7: for (size_t i=3;i<n;i+=4) group(i-3,4); break;
    case 9: if (n>=3) group(0,n); break;
    default: set_gl_err(c,GL_INVALID_OPERATION_V);
    }
}

static wgl_ctx* gl_legacy_ctx() {
    auto* c=cur_ctx();
    if (c && c->in_begin) { set_gl_err(c,GL_INVALID_OPERATION_V); return nullptr; }
    return c;
}
void TRT_GUEST_ABI trt_glSelectBuffer(i32 count,u32* dest) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c) return;
    if (c->legacy.mode==select_mode) return set_gl_err(c,GL_INVALID_OPERATION_V);
    if (count<0 || (count && !dest)) return set_gl_err(c,GL_INVALID_VALUE_V);
    c->legacy.selection=dest;
    c->legacy.select_cap=count;
}
void TRT_GUEST_ABI trt_glFeedbackBuffer(i32 count,u32 type,float* dest) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c) return;
    if (c->legacy.mode==feedback_mode) return set_gl_err(c,GL_INVALID_OPERATION_V);
    if (count<0 || (count && !dest)) return set_gl_err(c,GL_INVALID_VALUE_V);
    if (type<0x600 || type>0x604) return set_gl_err(c,GL_INVALID_ENUM_V);
    c->legacy.feedback=dest;
    c->legacy.feedback_cap=count;
    c->legacy.type=type;
}
i32 TRT_GUEST_ABI trt_glRenderMode(u32 mode) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c) return 0;
    auto& h=c->legacy;
    if (mode<render_mode || mode>select_mode) { set_gl_err(c,GL_INVALID_ENUM_V); return 0; }
    if ((mode==feedback_mode && !h.feedback_cap) || (mode==select_mode && !h.select_cap)) {
        set_gl_err(c,GL_INVALID_OPERATION_V); return 0;
    }
    if (h.mode==select_mode) gl_finish_hit(c);
    i32 n=h.overflow ? -1 : i32(h.mode==select_mode ? h.records : h.used);
    h.mode=mode; h.used=h.records=0; h.hit=h.overflow=false;
    h.names.clear();
    return n;
}
void TRT_GUEST_ABI trt_glPassThrough(float token) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx();
    if (c && c->legacy.mode==feedback_mode) {
        gl_feedback_emit(c,0x700); gl_feedback_emit(c,token);
    }
}
static void gl_names(int op,u32 value) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c || c->legacy.mode!=select_mode) return;
    auto& stack=c->legacy.names;
    if (op==1 && stack.size()>=64) return set_gl_err(c,GL_STACK_OVERFLOW_V);
    if (op==2 && stack.empty()) return set_gl_err(c,GL_STACK_UNDERFLOW_V);
    if (op==3 && stack.empty()) return set_gl_err(c,GL_INVALID_OPERATION_V);
    gl_finish_hit(c);
    if (!op) stack.clear();
    else if (op==1) stack.push_back(value);
    else if (op==2) stack.pop_back();
    else stack.back()=value;
}
void TRT_GUEST_ABI trt_glInitNames() { gl_names(0,0); }
void TRT_GUEST_ABI trt_glPushName(u32 name) { gl_names(1,name); }
void TRT_GUEST_ABI trt_glPopName() { gl_names(2,0); }
void TRT_GUEST_ABI trt_glLoadName(u32 name) { gl_names(3,name); }

void TRT_GUEST_ABI trt_glClearAccum(float r,float g,float b,float a) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    if (auto* c=gl_legacy_ctx()) {
        float values[]={r,g,b,a};
        for(int i=0;i<4;i++) c->legacy.accum[i]=std::clamp(values[i],-1.f,1.f);
    }
}
void TRT_GUEST_ABI trt_glClearIndex(float x) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    if (auto* c=gl_legacy_ctx()) c->legacy.index=x;
}
void TRT_GUEST_ABI trt_glIndexMask(u32 mask) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    if (auto* c=gl_legacy_ctx()) c->legacy.mask=mask;
}
void TRT_GUEST_ABI trt_glLineStipple(i32 factor,u16 pattern) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    if (auto* c=gl_legacy_ctx()) {
        c->legacy.repeat=std::clamp(factor,1,256);
        c->legacy.pattern=pattern;
    }
}
void TRT_GUEST_ABI trt_glPolygonStipple(const u8* bitmap) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    if (auto* c=gl_legacy_ctx()) {
        if (!bitmap) return set_gl_err(c,GL_INVALID_VALUE_V);
        memcpy(c->legacy.stipple,bitmap,128);
    }
}
void TRT_GUEST_ABI trt_glGetPolygonStipple(u8* bitmap) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    if (auto* c=gl_legacy_ctx()) if (bitmap) memcpy(bitmap,c->legacy.stipple,128);
}
// Store a plane in eye coordinates by solving transpose(modelview)*p = eq.
static bool gl_eye_plane(wgl_ctx* c,const double* eq,double* result) {
    double m[4][5];
    for (int i=0;i<4;i++) {
        for (int j=0;j<4;j++) m[i][j]=c->mv_stack.back().m[i*4+j];
        m[i][4]=eq[i];
    }
    for (int i=0;i<4;i++) {
        for (int j=i+1;j<4;j++) if (std::abs(m[j][i])>std::abs(m[i][i])) std::swap(m[i],m[j]);
        if (!m[i][i]) return false;
        double scale=m[i][i];
        for (auto& v:m[i]) v/=scale;
        for (int j=0;j<4;j++) if (i!=j) {
            double f=m[j][i];
            for (int k=0;k<5;k++) m[j][k]-=f*m[i][k];
        }
    }
    for (int i=0;i<4;i++) result[i]=m[i][4];
    return true;
}
void TRT_GUEST_ABI trt_glClipPlane(u32 plane,const double* eq) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c) return;
    if (plane-0x3000u>=6) return set_gl_err(c,GL_INVALID_ENUM_V);
    if (!eq || !gl_eye_plane(c,eq,c->legacy.clip[plane-0x3000])) set_gl_err(c,GL_INVALID_VALUE_V);
}
void TRT_GUEST_ABI trt_glGetClipPlane(u32 plane,double* eq) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c) return;
    if (plane-0x3000u>=6) return set_gl_err(c,GL_INVALID_ENUM_V);
    if (eq) memcpy(eq,c->legacy.clip[plane-0x3000],32);
}
void TRT_GUEST_ABI trt_glTexGendv(u32 coord,u32 key,const double* value) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c || !value) return;
    if (coord-GL_S_V>=4) return set_gl_err(c,GL_INVALID_ENUM_V);
    u32 i=coord-GL_S_V;
    if (key==GL_TEXTURE_GEN_MODE_V) {
        double v=*value;
        if (!(v==0x2400 || v==0x2401 || v==0x2402 || v==0x8511 || v==0x8512))
            return set_gl_err(c,GL_INVALID_ENUM_V);
        c->texgen_mode[i]=int(v);
    } else if (key==0x2501) memcpy(c->legacy.object[i],value,32);
    else if (key==0x2502) {
        if (!gl_eye_plane(c,value,c->legacy.eye[i])) set_gl_err(c,GL_INVALID_VALUE_V);
    } else set_gl_err(c,GL_INVALID_ENUM_V);
}
void TRT_GUEST_ABI trt_glTexGend(u32 coord,u32 key,double value) {
    if (key!=GL_TEXTURE_GEN_MODE_V) {
        std::lock_guard<std::mutex> lk(g_gl_mu);
        if (auto* c=gl_legacy_ctx()) set_gl_err(c,GL_INVALID_ENUM_V);
        return;
    }
    trt_glTexGendv(coord,key,&value);
}
void TRT_GUEST_ABI trt_glTexGenf(u32 coord,u32 key,float value) { trt_glTexGend(coord,key,value); }
void TRT_GUEST_ABI trt_glLighti(u32 light,u32 key,i32 value) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=gl_legacy_ctx(); if (!c) return;
    if (light-0x4000u>=8 || key-0x1205u>=5) return set_gl_err(c,GL_INVALID_ENUM_V);
    if (value<0 || (key==0x1205 && value>128) || (key==0x1206 && value>90 && value!=180))
        return set_gl_err(c,GL_INVALID_VALUE_V);
    c->legacy.light[light-0x4000][key-0x1205]=value;
}
void TRT_GUEST_ABI trt_glMateriali(u32 face,u32 key,i32 value) {
    std::lock_guard<std::mutex> lk(g_gl_mu);
    auto* c=cur_ctx(); if (!c) return;
    if ((face!=0x404 && face!=0x405 && face!=0x408) || key!=0x1601) return set_gl_err(c,GL_INVALID_ENUM_V);
    if (value<0 || value>128) return set_gl_err(c,GL_INVALID_VALUE_V);
    if (face!=0x405) c->legacy.shine[0]=value;
    if (face!=0x404) c->legacy.shine[1]=value;
}
