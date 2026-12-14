// Exercise resolver -> trap -> guest memory. No host reinterpret_cast of
// the intrinsic marker is valid. Keep failure probes off the happy path.
static void test_legacy_dispatch() {
    x86_context ctx{};
    x86_cpu_init(&ctx);
    if (x86_mem_commit(&ctx,0x10000,0x10000)) {
        check(false,"legacy stack"); x86_cpu_reset(&ctx); return;
    }
    ctx.running=1; ctx.regs.esp=0x1f000; ctx.seh_sentinel=0x1ff00;
    const char* vc10="msvcr100.dll", *vc12="msvcr120.dll", *omp="vcomp120.dll";
    auto call=[&](const char* dll,const char* name,std::initializer_list<u32> words,int fixed=-1) -> u32 {
        auto* marker=trt_pe32_crt_intrinsic(dll,name);
        check(marker!=nullptr,name);
        if (!marker) return UINT32_MAX;
        const auto va=trt_pe32_bind_dynamic(dll,name,0,marker);
        if (!trt_pe32_is_trap(va)) { check(false,name); return UINT32_MAX; }
        u32 sp=ctx.regs.esp;
        for (auto arg:words) { sp+=4; x86_mem_write32(&ctx,sp,arg); }
        int n=-1,c=-1;
        auto result=x86_dispatch_import(&ctx,(va-TRT_PE32_TRAP_BASE)/4,dll,name,&n,&c);
        check(ctx.running && c==1 && n==(fixed<0?int(words.size()):fixed),name);
        return result;
    };
    auto bytes=[&](u32 a){return (char*)ctx.mem.base+a;};
    const u32 a=0x11000,b=0x12000,c=0x13000;
    strcpy(bytes(a),"one TWO");
    check(call(vc10,"_strupr_s",{a,8})==0 && !strcmp(bytes(a),"ONE TWO"),"case and capacity");
    check(call(vc12,"memmove",{a+1,a,7})==a+1 && !memcmp(bytes(a),"OONE TWO",8),"overlap");
    check(!call(vc12,"memcpy",{0xfffffffe,a,8}),"wrapped copy refused");
    check(call(vc10,"_itow_s",{u32(-123),a,8,10})==0 && call(vc12,"_wtoi",{a})==u32(-123),"negative conversion");
    check(call(vc10,"_itow_s",{42,a,2,10})==ERANGE && !x86_mem_read16(&ctx,a),"short itow buffer");
    memcpy(bytes(a),u"red,blue",18);
    memcpy(bytes(b),u",",4);
    check(call(vc12,"wcstok",{a,b})==a && call(vc12,"wcstok",{0,b})==a+8 && !call(vc12,"wcstok",{0,b}),"wide cursor");
    strcpy(bytes(a),"%d %s"); strcpy(bytes(b),"ink");
    check(call(vc10,"sprintf_s",{c,12,a,17,b},3)==6 && !strcmp(bytes(c),"17 ink"),"guest varargs");
    check(call(vc10,"sscanf_s",{c,a,b,b+16,4},2)==2 && x86_mem_read32(&ctx,b)==17 &&
          !strcmp(bytes(b+16),"ink"),"guest secure scan");
    check(call(vc10,"sscanf_s",{c,a,0xfffffffe,b,4},2)==UINT32_MAX,"wrapped scan refused");
    call(vc12,"_except1",{1,0,0,0,0,0xbff00000,0x37f,0});
    check(std::isinf(ctx.regs.fpu[ctx.regs.fpu_top]) && ctx.regs.fpu[ctx.regs.fpu_top]<0,"masked overflow returns signed infinity in ST0");
    call(omp,"_vcomp_for_static_simple_init",{7,13,2,1,b,c});
    check(x86_mem_read32(&ctx,b)==7 && x86_mem_read32(&ctx,c)==13,"single worker range");
    call(omp,"_vcomp_for_dynamic_init",{0x42,8,21,1,4});
    call(omp,"_vcomp_enter_critsect",{b});
    call(omp,"_vcomp_leave_critsect",{b});
    // mov eax,[esp+4] / inc dword [eax] / ret
    const u8 callback[]={0x8b,0x44,0x24,0x04,0xff,0x00,0xc3};
    memcpy(bytes(a),callback,sizeof(callback));
    call(omp,"_vcomp_fork",{1,1,a,c},3);
    check(x86_mem_read32(&ctx,c)==14,"serial fork executes guest callback once");
    check(call(omp,"_vcomp_for_dynamic_next",{b,c})==1 && x86_mem_read32(&ctx,b)==8 &&
          x86_mem_read32(&ctx,c)==21 && !call(omp,"_vcomp_for_dynamic_next",{b,c}),"outer cursor survives nested fork");
    check(!trt_pe32_crt_intrinsic("other.dll","memcpy") && !trt_pe32_crt_intrinsic(vc10,"memcpy_more"),"exact module and symbol");
    x86_cpu_reset(&ctx);
}
