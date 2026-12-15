#!/usr/bin/env python3
"""Compare SPU inserts before and after AVX2 lowering on LLVM, independently of games.

Requires libLLVM-19.so, a C linker driver and a Linux x64 host with AVX2.
Run python3 spu_insert_codegen.py. Select a different LLVM via LLVM_LIBRARY.
"""
import ctypes as c
import os
import pathlib
import random
import re
import subprocess
import tempfile

lib = c.CDLL(os.environ.get('LLVM_LIBRARY','libLLVM-19.so'))
P, S, I, Z, V = c.c_void_p, c.c_char_p, c.c_uint, c.c_size_t, c.byref

def bind(name, ret, *args):
    f = getattr(lib, 'LLVM' + name)
    f.argtypes, f.restype = list(args), ret
    return f

for kind in ('TargetInfo', 'Target', 'TargetMC', 'AsmPrinter'):
    bind('InitializeX86' + kind, None)()
get_target = bind('GetTargetFromTriple', I, S, P, P)
create_machine = bind('CreateTargetMachine', P, P, S, S, S, I, I, I)
create_context = bind('ContextCreate', P)
create_buffer = bind('CreateMemoryBufferWithMemoryRangeCopy', P, S, Z, S)
parse = bind('ParseIRInContext', I, P, P, P, P)
run = bind('RunPasses', P, P, S, P, P)
error_string = bind('GetErrorMessage', S, P)
create_options = bind('CreatePassBuilderOptions', P)
emit = bind('TargetMachineEmitToMemoryBuffer', I, P, P, I, P, P)
start = bind('GetBufferStart', P, P)
length = bind('GetBufferSize', Z, P)

def codegen(ir, triple, kind):
    msg, target, mod, memory = S(), P(), P(), P()
    assert not get_target(triple, V(target), V(msg)), msg.value
    tm = create_machine(target, triple, b'znver2', b'', 2, 2, 0)
    data = b'target triple = "' + triple + b'"\n' + ir.encode()
    buf = create_buffer(data, len(data), b'spu')
    assert not parse(create_context(), buf, V(mod), V(msg)), msg.value
    pipeline = b'verify,function(early-cse<memssa>,simplifycfg,instcombine,dse,loop-mssa(licm),adce),verify'
    err = run(mod, pipeline, tm, create_options())
    assert not err, error_string(err)
    assert not emit(tm, mod, kind, V(msg), V(memory)), msg.value
    return c.string_at(start(memory),length(memory))

def function(bits, mask, lowered):
    lanes = 128 // bits
    typ = f'<{lanes} x i{bits}>'
    name = ('mask' if mask else 'data') + str(bits) + ('_new' if lowered else '_old')
    offset = {8:12, 16:6, 32:3, 64:1}[bits]
    body = f"""define void @{name}(ptr %a, ptr %b, i32 %addr, ptr %result) {{
  %inv = xor i32 %addr, -1
  %shift = lshr i32 %inv, {(bits // 8).bit_length()-1}
  %idx = and i32 %shift, {lanes - 1}
"""
    if mask:
        body += '  %base = bitcast <16 x i8> <' + ', '.join(f'i8 {31-i}' for i in range(16)) + f'> to {typ}\n'
        scalar = str(0x01020304050607 if bits == 64 else (0x010203 & ((1<<bits)-1)))
    else:
        body += f"""  %src = load {typ}, ptr %a, align 1
  %base = load {typ}, ptr %b, align 1
  %val = extractelement {typ} %src, i32 {offset}
"""
        scalar = '%val'
    if lowered:
        index = '%idx'
        if bits != 32:
            body += f"  %lane = {'trunc' if bits < 32 else 'zext'} i32 %idx to i{bits}\n"
            index = '%lane'
        for stem, value in [('i',index),('v',scalar)]:
            body += f"""  %{stem}first = insertelement {typ} poison, i{bits} {value}, i32 0
  %{stem}all = shufflevector {typ} %{stem}first, {typ} poison, <{lanes} x i32> zeroinitializer
"""
        order = ', '.join(f'i{bits} {i}' for i in range(lanes))
        body += f"""  %test = icmp eq {typ} %iall, <{order}>
  %out = select <{lanes} x i1> %test, {typ} %vall, {typ} %base
"""
    else:
        body += f'  %out = insertelement {typ} %base, i{bits} {scalar}, i32 %idx\n'
    return body + f'  store {typ} %out, ptr %result, align 1\n  ret void\n}}\n'

widths = [8,16,32,64]
ir = ''.join(function(bits,mask,new) for bits in widths for mask in [False, True] for new in [False, True])

for target in (b'x86_64-pc-windows-msvc', b'x86_64-unknown-linux-gnu'):
    asm = codegen(ir, target, 0).decode()
    print(target.decode(), 'znver2 vector stack references before/after')
    for mode in ('mask','data'):
        for bits in widths:
            counts = []
            for variant in ('old','new'):
                name = f'{mode}{bits}_{variant}'
                fn = asm.split(name + ':', 1)[1].split('retq',1)[0]
                counts.append(len(re.findall(r'\(%r(?:sp|bp)', fn)))
                if os.environ.get('DUMP') == name: print(fn)
            print(mode,bits,*counts)
            assert counts[1] == 0, fn

with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory)
    (path/'spu.o').write_bytes(codegen(ir, b'x86_64-unknown-linux-gnu', 1))
    subprocess.run(['cc','-shared',str(path/'spu.o'),'-o',str(path/'spu.so')],check=True)
    kernel = c.CDLL(str(path/'spu.so'))
    rng = random.Random(73)
    def function_ptr(name):
        fn = getattr(kernel,name)
        fn.argtypes, fn.restype = [P,P,I,P], None
        return fn
    cases = 0
    out = c.create_string_buffer(16)
    for bits in widths:
        n = bits//8
        for mode in ('mask','data'):
            old, new = (function_ptr(f'{mode}{bits}_{kind}') for kind in ('old','new'))
            for i in range(16384):
                a, b = rng.randbytes(16), rng.randbytes(16)
                addr = (rng.getrandbits(32) & ~15) | (i & 15)
                dst = (~addr & 15) & -n
                if mode == 'mask':
                    reference = bytearray(range(31,15,-1))
                    inserted = bytes(reversed(range(8 if n == 8 else 4)))[:n]
                else:
                    reference = bytearray(b)
                    src = 8 if n == 8 else 12
                    inserted = a[src:src+n]
                reference[dst:dst+n] = inserted
                for fn in old, new:
                    fn(a,b,addr,out)
                    assert out.raw == reference, (bits,mode,addr,out.raw.hex(),reference.hex())
                cases += 1
    print(cases, 'differential tests passed (each old and new vs scalar reference)')
