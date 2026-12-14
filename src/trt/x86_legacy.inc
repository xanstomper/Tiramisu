// Legacy PE32 CRT. All pointers returned to the program are guest addresses.
// Microsoft wchar_t is two bytes, including on hosts with 4-byte wchar_t.
#include <cwctype>
#include <cerrno>

static int x86_legacy_extra(x86_context* ctx, const char* module, const char* symbol,
                            const u32* args, u32* out) {
    if ((!mod_eq(module, "msvcr100") && !mod_eq(module, "msvcr120")) ||
        trt_legacy_slots(module, symbol) < 0) return 0;
    auto is = [&](const char* s) { return !strcmp(s, symbol); };
    auto fail = [&](int err = EINVAL, u32 result = 0) {
        x86_crt_set_errno(ctx, err);
        *out = result;
        return 1;
    };
    auto span = [&](u32 a, u64 n) {
        return n <= UINT32_MAX && (!n || x86_nt_span(ctx,a,u32(n)));
    };
    auto narrow = [&](u32 a) -> char* {
        u64 end;
        return x86_ansi_string_end(ctx, a, &end) ? (char*)(ctx->mem.base+a) : nullptr;
    };
    auto wide = [&](u32 a) -> u16* {
        return a && !(a&1) && x86_process_text(ctx,a,true,false) ? (u16*)(ctx->mem.base+a) : nullptr;
    };
    auto length = [](const u16* p) { u32 n=0; while(p[n]) ++n; return n; };
    const u32 a = args[0];
    if (is("memcmp") || is("memmove") || is("memcpy") || is("memset") || is("memchr")) {
        const u32 b=args[1], n=args[2];
        if (!span(a,n) || (!(is("memchr") || is("memset")) && !span(b,n))) return fail();
        auto* p=ctx->mem.base+a;
        *out=a;
        if (is("memcmp")) *out=memcmp(p,ctx->mem.base+b,n);
        else if (is("memset")) memset(p,b,n);
        else if (is("memchr")) {
            auto* hit=(u8*)memchr(p,b,n);
            *out=hit ? a+u32(hit-p) : 0;
        } else memmove(p,ctx->mem.base+b,n);
        return 1;
    }
    if (is("strlen") || is("strpbrk") || is("_strupr") || is("_strupr_s") ||
        is("_atoi64") || is("strtod")) {
        if (is("_strupr_s")) {
            if (!a || !args[1] || !span(a,args[1])) return fail(EINVAL,EINVAL);
            if (!memchr(ctx->mem.base+a,0,args[1])) {
                x86_mem_write8(ctx,a,0);
                return fail(EINVAL,EINVAL);
            }
        }
        auto* p=narrow(a);
        if (!p) return fail();
        if (is("strlen")) *out=u32(strlen(p));
        else if (is("strpbrk")) {
            auto* set=narrow(args[1]);
            if (!set) return fail();
            auto* hit=strpbrk(p,set);
            *out=hit ? a+u32(hit-p) : 0;
        } else if (is("_atoi64")) {
            errno=0;
            auto val=strtoll(p,nullptr,10);
            if (errno==ERANGE) x86_crt_set_errno(ctx,ERANGE);
            x86_crt_out64(ctx,out,val);
        } else if (is("strtod")) {
            if (args[1] && !span(args[1],4)) return fail();
            char* end=nullptr;
            errno=0;
            double val=strtod(p,&end);
            if (errno==ERANGE) x86_crt_set_errno(ctx,ERANGE);
            if (args[1]) x86_mem_write32(ctx,args[1],a+u32(end-p));
            x86_crt_out_double(ctx,out,val);
        } else {
            for (;*p;++p) *p=char(toupper((unsigned char)*p));
            *out=is("_strupr") ? a : 0;
        }
        return 1;
    }
    if (is("strcat") || is("strcpy")) {
        const char* src=narrow(args[1]);
        auto* dest=is("strcat") ? narrow(a) : nullptr;
        if (!src || (!dest && is("strcat"))) return fail();
        size_t off=dest ? strlen(dest) : 0, bytes=strlen(src)+1;
        if (!span(a,off+bytes)) return fail();
        memmove(ctx->mem.base+a+off,src,bytes);
        *out=a;
        return 1;
    }
    if (is("iswspace")) { *out=iswspace(u16(a)) ? 8 : 0; return 1; }
    if (is("_ismbblead")) {
        // Use the active CRT code page rather than the Linux locale.
        auto fn=reinterpret_cast<i32(TRT_GUEST_ABI*)(u32)>(trt_resolve_export("msvcrt.dll",symbol,0));
        if (!fn || (void*)fn==(void*)&trt_stub_thunk) return 0;
        *out=fn(a);
        return 1;
    }
    if (is("_wcsupr") || is("_wcsupr_s") || is("_wcslwr_s")) {
        bool safe=!is("_wcsupr");
        if (!a || (a&1) || (safe && (!args[1] || !span(a,2ull*args[1]))))
            return fail(EINVAL,safe ? EINVAL : 0);
        auto* p=wide(a);
        if (!p || (safe && length(p)>=args[1])) {
            if (safe) x86_mem_write16(ctx,a,0);
            return fail(EINVAL,safe ? EINVAL : 0);
        }
        bool lower=is("_wcslwr_s");
        for (;*p;++p) *p=u16(lower ? towlower(*p) : towupper(*p));
        *out=safe ? 0 : a;
        return 1;
    }
    if (is("wcscpy_s") || is("wcsncpy")) {
        const bool safe=is("wcscpy_s");
        const u32 n=args[safe ? 1 : 2], src=args[safe ? 2 : 1];
        if (!safe && !n) { *out=a; return 1; }
        if (!n || (a&1) || !span(a,2ull*n)) return fail(EINVAL,safe ? EINVAL : 0);
        u32 i=0;
        for (;i<n;++i) {
            if ((src&1) || !span(src,2ull*i+2)) {
                if (safe) x86_mem_write16(ctx,a,0);
                return fail(EINVAL,safe ? EINVAL : 0);
            }
            const auto ch=x86_mem_read16(ctx,src+2*i);
            if (!ch) break;
            x86_mem_write16(ctx,a+2*i,ch);
        }
        if (safe && i==n) { x86_mem_write16(ctx,a,0); return fail(ERANGE,ERANGE); }
        if (i<n) memset(ctx->mem.base+a+2*i,0,safe ? 2 : 2ull*(n-i));
        *out=safe ? 0 : a;
        return 1;
    }
    if (is("wcsncmp") || is("_wcsicmp") || is("_wcsnicmp")) {
        const u32 b=args[1], limit=is("_wcsicmp") ? UINT32_MAX : args[2];
        const bool fold=!is("wcsncmp");
        *out=0;
        for (u64 i=0;i<limit;++i) {
            if (a+2*i>UINT32_MAX || b+2*i>UINT32_MAX || !span(a+2*i,2) || !span(b+2*i,2)) return fail();
            int l=x86_mem_read16(ctx,a+2*i), r=x86_mem_read16(ctx,b+2*i);
            if (fold) { l=towlower(l); r=towlower(r); }
            if (l!=r || !l) { *out=l-r; break; }
        }
        return 1;
    }
    if (is("wcsstr") || is("wcschr") || is("wcstok")) {
        auto& st=x86_crt_for(ctx);
        std::lock_guard<std::mutex> lock(st.tokens_guard);
        u32 tid=ctx->regs.fs_base;
        u32 start=a;
        if (is("wcstok") && !a) {
            auto it=st.wcs_tokens.find(tid);
            if (it==st.wcs_tokens.end()) { *out=0; return 1; }
            start=it->second;
        }
        auto* p=wide(start);
        auto* q=is("wcschr") ? nullptr : wide(args[1]);
        if (!p || (!q && !is("wcschr"))) return fail();
        const u32 n=length(p);
        *out=0;
        if (!q) {
            for (u32 i=0;i<=n;i++) if (p[i]==u16(args[1])) { *out=start+2*i; break; }
        } else if (is("wcsstr")) {
            u32 m=length(q);
            for (u32 i=0;i+m<=n;i++) if (!memcmp(p+i,q,2*m)) { *out=start+2*i; break; }
        } else {
            auto delim=[&](u16 c){ for(auto* t=q;*t;t++) if (*t==c) return true; return false; };
            u32 i=0;
            while (i<n && delim(p[i])) ++i;
            if (i<n) *out=start+2*i;
            while (i<n && !delim(p[i])) ++i;
            if (i<n) { p[i]=0; st.wcs_tokens[tid]=start+2*(i+1); }
            else st.wcs_tokens.erase(tid);
        }
        return 1;
    }
    if (is("_wtoi") || is("_wtoll") || is("wcstoul")) {
        auto* p=wide(a);
        if (!p) return fail();
        std::string text;
        while (*p && *p<128) text+=char(*p++);
        errno=0;
        if (is("wcstoul")) {
            u32 base=args[2];
            if ((args[1] && !span(args[1],4)) || base==1 || base>36) return fail();
            char* end=nullptr;
            auto* first=text.c_str()+strspn(text.c_str()," \t\n\r\v\f");
            bool neg=*first=='-';
            const char* digits=first+neg;
            if (neg && (*digits=='-' || *digits=='+' || isspace((unsigned char)*digits))) end=(char*)digits;
            auto v=end ? 0 : strtoull(digits,&end,base);
            if (args[1]) x86_mem_write32(ctx,args[1],a+(end==digits ? 0 : 2*u32(end-text.c_str())));
            if (errno==ERANGE || v>UINT32_MAX) return fail(ERANGE,UINT32_MAX);
            *out=neg ? 0u-u32(v) : u32(v);
        } else {
            auto v=strtoll(text.c_str(),nullptr,10);
            if (errno==ERANGE) x86_crt_set_errno(ctx,ERANGE);
            if (is("_wtoll")) x86_crt_out64(ctx,out,v);
            else *out=u32(v);
        }
        return 1;
    }
    if (is("_itow") || is("_ltow") || is("_ultow") || is("_itow_s") || is("_i64toa")) {
        bool big=is("_i64toa"), safe=is("_itow_s");
        u32 dest=args[1+big], base=args[2+big+safe];
        u64 v=big ? a+(u64(args[1])<<32) : a;
        if (base<2 || base>36 || !dest || (!big && dest%2) ||
            (safe && (!args[2] || !span(dest,2ull*args[2])))) return fail(EINVAL,safe ? EINVAL : 0);
        bool neg=base==10 && !is("_ultow") && (big ? i64(v)<0 : i32(a)<0);
        if (neg) v=big ? 0ull-v : (0u-a);
        char buf[68]={};
        int i=66;
        do { buf[--i]="0123456789abcdefghijklmnopqrstuvwxyz"[v%base]; v/=base; } while(v);
        if (neg) buf[--i]='-';
        u32 len=67-i;
        if (safe && len>args[2]) { x86_mem_write16(ctx,dest,0); return fail(ERANGE,ERANGE); }
        if (!span(dest,len*(big ? 1 : 2))) return fail();
        if (big) memcpy(ctx->mem.base+dest,buf+i,len);
        else for (u32 j=0;j<len;j++) x86_mem_write16(ctx,dest+j*2,buf[i+j]);
        *out=safe ? 0 : dest;
        return 1;
    }
    if (is("_makepath_s")) {
        u32 cap=args[1];
        if (!a || !cap || !span(a,cap)) return fail(EINVAL,EINVAL);
        std::string path;
        for (int i=2;i<=5;i++) {
            if (!args[i]) continue;
            const char* s=narrow(args[i]);
            if (!s) { x86_mem_write8(ctx,a,0); return fail(EINVAL,EINVAL); }
            if (!*s) continue;
            if (i==2) { path+=*s; path+=':'; continue; }
            if (i==5 && *s!='.') path+='.';
            path+=s;
            if (i==3 && path.back()!='/' && path.back()!='\\') path+='\\';
        }
        if (path.size()>=cap) { x86_mem_write8(ctx,a,0); return fail(ERANGE,ERANGE); }
        memcpy(ctx->mem.base+a,path.c_str(),path.size()+1);
        *out=0;
        return 1;
    }
    if (is("_wsplitpath")) {
        auto* p=wide(a);
        if (!p) return fail();
        u32 n=length(p), drive=n>=2 && p[1]==':' ? 2 : 0, file=drive, ext=n;
        for(u32 i=drive;i<n;++i) {
            if(p[i]=='/' || p[i]=='\\') { file=i+1; ext=n; }
            else if(p[i]=='.') ext=i;
        }
        u32 parts[]={0,drive,file,ext,n};
        for(int i=1;i<=4;i++) if(args[i]) {
            u32 bytes=2*(parts[i]-parts[i-1]);
            if (!span(args[i],bytes+2)) return fail();
            memmove(ctx->mem.base+args[i],p+parts[i-1],bytes);
            x86_mem_write16(ctx,args[i]+bytes,0);
        }
        *out=0;
        return 1;
    }
    if (is("cos") || is("sin") || is("modf") || is("_isnan") || is("_copysign") || is("_gcvt")) {
        double v;
        memcpy(&v,args,8);
        if (is("cos")) v=std::cos(v);
        else if (is("sin")) v=std::sin(v);
        else if (is("_isnan")) { *out=std::isnan(v); return 1; }
        else if (is("_gcvt")) {
            if (!args[2] || args[2]>64) return fail();
            char buf[96];
            int n=snprintf(buf,sizeof(buf),"%.*g",int(args[2]),v);
            if (n<0 || n>=int(sizeof(buf)) || !span(args[3],n+1)) return fail();
            memcpy(ctx->mem.base+args[3],buf,n+1);
            *out=args[3];
            return 1;
        } else if (is("_copysign")) {
            double sign;
            memcpy(&sign,args+2,8);
            v=std::copysign(v,sign);
        } else {
            if (!span(args[2],8)) return fail();
            double ip;
            v=std::modf(v,&ip);
            memcpy(ctx->mem.base+args[2],&ip,8);
        }
        x86_crt_out_double(ctx,out,v);
        return 1;
    }
    if (is("getc")) return x86_special_crt_fileio(ctx,module,"fgetc",args,out);
    if (is("_write") || is("_lseek") || is("_isatty")) {
        std::lock_guard<std::mutex> guard(x86_crt_for(ctx).crt_files_mutex);
        int fd=x86_crt_host_fd(ctx,a), err=0;
        if (is("_isatty")) {
            if (fd<0 && a>2) return fail(EBADF);
            *out=0; // guest standard streams are redirected to the launch log
            return 1;
        }
        if (is("_write")) {
            if (!span(args[1],args[2]) || args[2]>INT32_MAX) return fail(EINVAL,UINT32_MAX);
            if (fd<0 && (a==1 || a==2)) {
                if (!ctx->log || args[2]>1048576) return fail(EIO,UINT32_MAX);
                std::string s((char*)ctx->mem.base+args[1],args[2]);
                ctx->log(s.c_str());
                *out=args[2];
                return 1;
            }
            if (fd<0) return fail(EBADF,UINT32_MAX);
            *out=trt_crt_write_host(fd,ctx->mem.base+args[1],args[2],&err);
        } else {
            if (fd<0) return fail(EBADF,UINT32_MAX);
            auto pos=trt_crt_lseeki64_host(fd,i32(args[1]),args[2],&err);
            if (pos>INT32_MAX) return fail(ERANGE,UINT32_MAX);
            *out=u32(pos);
        }
        if (err) x86_crt_set_errno(ctx,err);
        return 1;
    }
    if (is("strftime") || is("remove") || is("_wputenv")) {
        auto f=trt_resolve_export("msvcrt.dll",symbol,0);
        if (!f || f==(void*)&trt_stub_thunk) return 0;
        if (is("strftime")) {
            if (!args[1] || !span(a,args[1]) || !narrow(args[2]) || !span(args[3],36)) return fail();
            using Fn=u64(TRT_GUEST_ABI*)(char*,u64,const char*,const void*);
            *out=reinterpret_cast<Fn>(f)((char*)ctx->mem.base+a,args[1],narrow(args[2]),ctx->mem.base+args[3]);
        } else if (is("remove")) {
            if (!narrow(a)) return fail(EINVAL,UINT32_MAX);
            *out=reinterpret_cast<i32(TRT_GUEST_ABI*)(const char*)>(f)(narrow(a));
        } else {
            if (!wide(a)) return fail(EINVAL,UINT32_MAX);
            *out=reinterpret_cast<i32(TRT_GUEST_ABI*)(const u16*)>(f)(wide(a));
        }
        return 1;
    }
    if (is("sscanf_s")) {
        if (ctx->regs.esp>UINT32_MAX-12 || !narrow(a) || !narrow(args[1])) return fail(EINVAL,UINT32_MAX);
        x86_va_cursor cur{ctx,ctx->regs.esp+12};
        const trt_crt_scan_reader rd{&cur,&x86_scan_next_out};
        *out=trt_crt_sscanf_va(narrow(a),narrow(args[1]),true,&rd);
        if (!cur.valid) return fail(EINVAL,UINT32_MAX);
        return 1;
    }
    if (is("printf") || is("wprintf") || is("sprintf_s") || is("_vsnwprintf") ||
        is("_vsnprintf") || is("_vswprintf_c_l")) {
        const bool unicode=is("wprintf") || is("_vsnwprintf") || is("_vswprintf_c_l");
        const bool console=is("printf") || is("wprintf");
        const bool secure=is("sprintf_s");
        const u32 format=console ? a : args[2];
        const u32 cap=console ? 65536 : args[1];
        const u32 off=console ? 8 : 16;
        if (ctx->regs.esp>UINT32_MAX-off || (!console && (!a || !cap || !span(a,cap*(unicode?2ull:1ull)))))
            return fail(EINVAL,UINT32_MAX);
        if (is("_vswprintf_c_l") && args[3]) return fail(EINVAL,UINT32_MAX);
        std::string tmp;
        const char* fmt=nullptr;
        if (unicode) {
            auto* f=wide(format);
            if (!f) return fail(EINVAL,UINT32_MAX);
            // Translate the default %s / %S polarity of the wide Microsoft CRT.
            bool conversion=false, modified=false;
            for (;*f;++f) {
                if (*f>127) return fail(EILSEQ,UINT32_MAX);
                char c=char(*f);
                if (!conversion) { conversion=c=='%'; modified=false; }
                else if (strchr("hlw",c)) { modified=true; if (c=='w') c='l'; }
                else if (strchr("%sScCdiuxXopfFeEgG",c)) {
                    if (!modified && (c=='s'||c=='S')) c=c=='s' ? 'S' : 's';
                    conversion=false;
                }
                tmp+=c;
            }
            fmt=tmp.c_str();
        } else fmt=narrow(format);
        if (!fmt) return fail(EINVAL,UINT32_MAX);
        const u32 va=console || secure ? ctx->regs.esp+off : args[is("_vswprintf_c_l") ? 4 : 3];
        x86_secure_fmt_reader fr{ctx,va};
        const trt_crt_va_reader reader{&fr,false,&x86_secure_fmt_int,&x86_secure_fmt_double,
                                       &x86_secure_fmt_string,&x86_secure_fmt_wstring};
        if (secure) {
            i32 error=0;
            auto* dest=(char*)ctx->mem.base+a;
            *out=trt_crt_format_secure(dest,cap,cap,fmt,&reader,&error);
            if (!fr.valid) { dest[0]=0; return fail(EINVAL,UINT32_MAX); }
            if (error) x86_crt_set_errno(ctx,error);
            return 1;
        }
        const u32 maxlen=std::min<u32>(cap,1048576);
        std::vector<char> buf(maxlen+1);
        int count=trt_crt_format_va(buf.data(),buf.size(),fmt,true,&reader);
        if (!fr.valid || count<0) return fail(EINVAL,UINT32_MAX);
        if (console) {
            if (!ctx->log || u32(count)>maxlen) return fail(EIO,UINT32_MAX);
            ctx->log(buf.data());
        } else {
            const bool term=is("_vswprintf_c_l");
            if (u32(count)>maxlen && maxlen<cap) return fail(ERANGE,UINT32_MAX);
            u32 n=std::min(cap,u32(count)+1);
            if (term && u32(count)>=cap) buf[cap-1]=0;
            if (unicode) for (u32 i=0;i<n;++i) x86_mem_write16(ctx,a+2*i,u8(buf[i]));
            else memcpy(ctx->mem.base+a,buf.data(),n);
            if (u32(count)>cap || (term && u32(count)==cap)) return fail(ERANGE,UINT32_MAX);
        }
        *out=count;
        return 1;
    }
    return 0;
}
