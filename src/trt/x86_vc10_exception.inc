// Guest-side MSVCR100 std::exception. The object contains a vtable pointer,
// a message pointer and a 32-bit ownership flag, all in the PE32 address space.
extern "C" char trt_pe32_intrinsic_marker;

static u32 x86_vc10_exception_vtable(x86_context* ctx) {
    auto& crt = x86_crt_for(ctx);
    std::lock_guard lock(crt.vc10_exception_guard);
    if (crt.vc10_exception_vtable) return crt.vc10_exception_vtable;

    const auto bind = [](const char* name) {
        return trt_pe32_bind_dynamic("msvcr100.dll", name, 0, &trt_pe32_intrinsic_marker);
    };
    const u32 deleting_dtor = bind(trt_vc10_exception_delete);
    const u32 what = bind(trt_vc10_exception_what);
    if (!deleting_dtor || !what) return 0;

    constexpr char unknown[] = "Unknown exception";
    const u32 block = x86_guest_alloc(ctx, 12 + sizeof(unknown), 1);
    if (!block) return 0;
    // Leave vtable[-1] empty until this guest class has a real RTTI locator.
    x86_mem_write32(ctx, block + 4, deleting_dtor);
    x86_mem_write32(ctx, block + 8, what);
    memcpy(ctx->mem.base + block + 12, unknown, sizeof(unknown));
    return crt.vc10_exception_vtable = block + 4;
}

static int x86_handle_vc10_exception(x86_context* ctx, const trt_vc10_exception_method& method,
                                    const u32* args, u32* out) {
    using Op = trt_vc10_exception_op;
    constexpr u32 object_size = 12;
    const Op op = method.op;
    const u32 self = ctx->regs.ecx;
    *out = 0;
    const auto fault = [&](u32 address, bool write = false) {
        const u32 params[] = {write ? 1u : 0u, address};
        x86_raise_guest_or_halt(ctx, 0xc0000005u, 0, 2, params, method.name);
        return 1;
    };
    const auto no_memory = [&] {
        x86_raise_guest_or_halt(ctx, 0xc0000017u, 0, 0, nullptr, method.name);
        return 1;
    };

    if (!x86_nt_span(ctx, self, object_size))
        return fault(self, op == Op::construct || op == Op::borrow || op == Op::copy ||
                           op == Op::empty || op == Op::assign);
    const auto destroy = [&](u32 object) {
        if (x86_mem_read32(ctx, object + 8))
            x86_guest_free(ctx, x86_mem_read32(ctx, object + 4));
    };
    if (op == Op::destroy) {
        destroy(self);
        return 1;
    }
    if (op == Op::delete_virtual) {
        if (args[0] & 2) {
            if (self < 4 || !x86_nt_span(ctx, self - 4, 4)) return fault(self - 4);
            const u32 count = x86_mem_read32(ctx, self - 4);
            if (count && (count > UINT32_MAX / object_size ||
                          !x86_nt_span(ctx, self, count * object_size))) return fault(self);
            for (u32 i = count; i > 0; --i) destroy(self + (i - 1) * object_size);
            x86_guest_free(ctx, self - 4);
        } else {
            destroy(self);
            if (args[0] & 1) x86_guest_free(ctx, self);
        }
        *out = self;
        return 1;
    }

    const u32 vtable = x86_vc10_exception_vtable(ctx);
    if (!vtable) return no_memory();
    if (op == Op::what) {
        const u32 message = x86_mem_read32(ctx, self + 4);
        *out = message ? message : vtable + 8;
        return 1;
    }

    u32 message = 0;
    bool owned = false;
    if (op == Op::construct || op == Op::borrow) {
        if (!x86_nt_span(ctx, args[0], 4)) return fault(args[0]);
        message = x86_mem_read32(ctx, args[0]);
        owned = message && op == Op::construct;
    } else if (op == Op::copy || op == Op::assign) {
        if (op == Op::assign && args[0] == self) {
            *out = self;
            return 1;
        }
        if (!x86_nt_span(ctx, args[0], object_size)) return fault(args[0]);
        message = x86_mem_read32(ctx, args[0] + 4);
        owned = message && x86_mem_read32(ctx, args[0] + 8);
    }
    if (owned) {
        u64 end;
        if (!x86_ansi_string_end(ctx, message, &end)) return fault(static_cast<u32>(end));
        const u32 bytes = static_cast<u32>(end - message + 1);
        const u32 copy = x86_guest_alloc(ctx, bytes, 0);
        if (!copy) return no_memory();
        memcpy(ctx->mem.base + copy, ctx->mem.base + message, bytes);
        message = copy;
    }
    if (op == Op::assign) destroy(self);
    x86_mem_write32(ctx, self, vtable);
    x86_mem_write32(ctx, self + 4, message);
    x86_mem_write32(ctx, self + 8, owned);
    *out = self;
    return 1;
}
