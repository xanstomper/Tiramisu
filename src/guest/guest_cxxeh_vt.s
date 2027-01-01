// Minimal type_info vftable symbol for a freestanding C++ EH guest. The
// catch matcher reads TypeDescriptor names directly, so the vtable entries
// are never called.
    .section .rdata,"dr"
    .globl "??_7type_info@@6B@"
"??_7type_info@@6B@":
    .quad 0
