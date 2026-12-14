// Serial OpenMP team for PE32. Calling conventions and loop flags checked
// against Wine dlls/vcomp/vcomp.spec and the Microsoft i686 import library.
// A nested fork has its own loop cursor. Never pass a guest callback to a
// native OpenMP runtime, even on machines that have one installed.
static int x86_vcomp_serial(x86_context* ctx,const char* module,const char* symbol,
                            const u32* a,u32* out) {
    if (!mod_eq(module,"vcomp120") || trt_legacy_slots(module,symbol)<0) return 0;
    auto& st=x86_crt_for(ctx);
    auto bad=[&](){
        ctx->execution=X86_EXEC_GUEST_ERROR;
        ctx->running=0;
        *out=0;
        return 1;
    };
    auto is=[&](const char* s){ return !strcmp(symbol,s); };
    *out=0;
    if (is("omp_get_thread_num") || is("_vcomp_barrier") || is("_vcomp_for_static_end"))
        return 1; // thread zero is the entire team
    if (is("_vcomp_enter_critsect") || is("_vcomp_leave_critsect")) {
        if (!x86_nt_span(ctx,a[0],4)) return bad();
        auto& mu=st.omp_locks[(a[0]>>2)%64];
        if (is("_vcomp_enter_critsect")) {
            mu.lock();
            std::lock_guard<std::mutex> lock(st.omp_guard);
            ++st.omp_owned[std::this_thread::get_id()][a[0]];
        } else {
            std::lock_guard<std::mutex> lock(st.omp_guard);
            auto it=st.omp_owned.find(std::this_thread::get_id());
            if (it==st.omp_owned.end() || !it->second.count(a[0])) return bad();
            if (!--it->second[a[0]]) it->second.erase(a[0]);
            if (it->second.empty()) st.omp_owned.erase(it);
            mu.unlock();
        }
        return 1;
    }
    auto tid=ctx->regs.fs_base;
    using Loop=x86_crt_state::serial_loop;
    if (is("_vcomp_fork")) {
        const u32 count=a[1], sp=ctx->regs.esp;
        if (!ctx->seh_sentinel || count>128 || !x86_nt_span(ctx,a[2],1) ||
            sp<4*(count+1) || !x86_nt_span(ctx,sp-4*(count+1),20+8*count)) return bad();
        std::vector<u32> argv(count);
        for (u32 i=0;i<count;i++) argv[i]=x86_mem_read32(ctx,sp+16+i*4);
        Loop saved;
        {
            std::lock_guard<std::mutex> lock(st.omp_guard);
            saved=st.omp_loops[tid];
            if (saved.depth>=32) return bad();
            st.omp_loops[tid]=Loop{0,0,false,saved.depth+1};
        }
        x86_call_guest(ctx,a[2],argv.data(),count);
        std::lock_guard<std::mutex> lock(st.omp_guard);
        st.omp_loops[tid]=saved;
        return 1;
    }
    if (is("_vcomp_for_dynamic_init")) {
        std::lock_guard<std::mutex> lock(st.omp_guard);
        auto& l=st.omp_loops[tid];
        l.first=a[1]; l.last=a[2]; l.ready=i32(a[3])>0;
        return 1;
    }
    bool dynamic=is("_vcomp_for_dynamic_next");
    const u32 left=a[dynamic ? 0 : 4], right=a[dynamic ? 1 : 5];
    if (!x86_nt_span(ctx,left,4) || !x86_nt_span(ctx,right,4)) return bad();
    if (dynamic) {
        std::lock_guard<std::mutex> lock(st.omp_guard);
        auto& l=st.omp_loops[tid];
        if (!l.ready) return 1;
        x86_mem_write32(ctx,left,l.first);
        x86_mem_write32(ctx,right,l.last);
        l.ready=false;
        *out=1;
    } else {
        x86_mem_write32(ctx,left,a[0]);
        x86_mem_write32(ctx,right,a[1]);
    }
    return 1;
}
