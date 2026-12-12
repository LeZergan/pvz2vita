"""Run compiled cache and pinned VitaGL link/ownership routines. Mock GPU only.

No game boot, device, emulator UI or rendered-output claim. Synthetic GXP has
no parameters; compiler entry is forbidden on the cached path. The first pair
starts compiled, a second pair starts uncompiled with identical tracked GLSL.
A third pass drops the session cache (a relaunch) and restores the pair from
the persistent cache through VitaGL's own serialize/glShaderBinary/link code;
only the file layer (pvz2_shader_cache_load/store) is replaced by Python.
"""
from pathlib import Path
import argparse, struct
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import *
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--loader-elf',type=Path,required=True)
a=p.parse_args()
u=Uc(UC_ARCH_ARM,UC_MODE_ARM)
u.mem_map(0x81000000,0x1000000);u.mem_map(0x83000000,0x200000)
u.reg_write(UC_ARM_REG_C1_C0_2,0xf00000);u.reg_write(UC_ARM_REG_FPEXC,0x40000000)
with a.loader_elf.open('rb') as f:
    elf=ELFFile(f)
    for seg in elf.iter_segments():
        if seg['p_type']=='PT_LOAD':u.mem_write(seg['p_vaddr'],seg.data())
    symbols={s.name:(s['st_value'],s['st_size']) for s in elf.get_section_by_name('.symtab').iter_symbols()}
def addr(name):return symbols[name][0]
def put(at,value):u.mem_write(at,struct.pack('<I',value))
def get(at):return struct.unpack('<I',u.mem_read(at,4))[0]
# VitaGL allocates each shader (820 bytes) and keeps a pointer table.
SHADER_SIZE=820
assert symbols['shaders'][1]==2048*4 and symbols['progs'][1]==1024*412
assert symbols['g_shader_diag'][1]==512*552
heap=0x83010000
allocations=[];native_links=0;finishes=0;releases=[];registered=[];disk=None;disk_loads=[]
def alloc(n):
    global heap
    at=heap;heap+=max(16,(n+15)&~15);assert heap<0x831e0000
    u.mem_write(at,bytes(n));return at
def string(s):
    b=s.encode()+b'\0';at=alloc(len(b));u.mem_write(at,b);return at
def ret(value=0):
    u.reg_write(UC_ARM_REG_R0,value&0xffffffff);u.reg_write(UC_ARM_REG_PC,u.reg_read(UC_ARM_REG_LR))
names=['malloc','free','vglMalloc','vglCalloc','vgl_free','sceKernelGetSystemTimeWide',
       'sceGxmShaderPatcherRegisterProgram','sceGxmProgramGetDefaultUniformBufferSize',
       'pvz2_shader_cache_load','pvz2_shader_cache_store','pvz2_shader_cache_release','pvz2_shader_cache_enabled',
       'sceClibMemcpy','sceClibMemmove','sceClibMemset',
       'sceGxmProgramGetParameterCount','sceGxmFinish','sceGxmShaderPatcherForceUnregisterProgram',
       'glsl_translator_set_process','glGetProgramiv','glLinkProgram',
       'pvz2_stall_native_wait','pvz2_stall_native_done','telemetry_log',
       'sceGxmProgramFindParameterByName','sceGxmProgramParameterGetCategory','sceGxmProgramParameterGetResourceIndex']
entries={addr(n)&~1:n for n in names if n in symbols}
assert {'sceClibMemcpy','sceClibMemset','glShaderBinary'}<=set(symbols)
def hook(uc,at,size,data):
    global native_links,finishes
    name=entries.get(at)
    x,y,z=[u.reg_read(r) for r in (UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2)]
    if name=='glsl_translator_set_process':raise AssertionError('Cache miss entered GLSL compiler')
    if name=='glLinkProgram':native_links+=1
    elif name in ('malloc','vglMalloc','vglCalloc'):
        n=x*y if name=='vglCalloc' else x
        out=alloc(n);allocations.append((name,n,out));ret(out)
    elif name in ('free','vgl_free'):releases.append(x);ret()
    elif name=='sceKernelGetSystemTimeWide':u.reg_write(UC_ARM_REG_R1,0);ret(1)
    elif name=='sceGxmProgramFindParameterByName':ret(0x83000000)
    elif name=='sceGxmProgramParameterGetCategory':ret(0)
    elif name=='sceGxmProgramParameterGetResourceIndex':ret(4)
    elif name in ('sceClibMemcpy','sceClibMemmove'):
        if z:u.mem_write(x,bytes(u.mem_read(y,z)))
        ret(x)
    elif name=='sceClibMemset':
        if z:u.mem_write(x,bytes([y&0xff])*z)
        ret(x)
    elif name=='sceGxmFinish':finishes+=1;ret()
    elif name=='sceGxmShaderPatcherRegisterProgram':put(z,0x82ff0000+len(registered)*16);registered.append(y);ret(0)
    elif name=='sceGxmProgramGetDefaultUniformBufferSize':ret(0)
    elif name=='pvz2_shader_cache_enabled' and disk is not None:ret(1)
    elif name in ('pvz2_shader_cache_load','pvz2_shader_cache_store','pvz2_shader_cache_release') and disk is not None:
        sp=u.reg_read(UC_ARM_REG_SP);w=u.reg_read(UC_ARM_REG_R3)
        key=(bytes(u.mem_read(x,y)),bytes(u.mem_read(z,w))) if name!='pvz2_shader_cache_release' else None
        if name=='pvz2_shader_cache_store':
            vb,vl,fb,fl=[get(sp+4*i) for i in range(4)]
            disk[key]=(bytes(u.mem_read(vb,vl)),bytes(u.mem_read(fb,fl)));ret(1)
        elif name=='pvz2_shader_cache_load':
            out=get(sp)
            if key not in disk:u.mem_write(out,bytes(20));ret(0)
            else:
                vb,fb=disk[key];a=alloc(len(vb));b=alloc(len(fb))
                u.mem_write(a,vb);u.mem_write(b,fb)
                for i,v in enumerate((a,a,len(vb),b,len(fb))):put(out+4*i,v)
                disk_loads.append(key);ret(1)
        else:u.mem_write(x,bytes(20));ret()
    elif name in ('sceGxmProgramGetParameterCount','sceGxmShaderPatcherForceUnregisterProgram',
                  'pvz2_stall_native_wait','pvz2_stall_native_done','telemetry_log'):ret()
u.hook_add(UC_HOOK_CODE,hook)
STOP=0x831ff000
def call(name,*args):
    u.reg_write(UC_ARM_REG_CPSR,0x10);u.reg_write(UC_ARM_REG_SP,0x831fe000);u.reg_write(UC_ARM_REG_LR,STOP)
    for reg,value in zip((UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2,UC_ARM_REG_R3),args):u.reg_write(reg,value)
    try:u.emu_start(addr(name),STOP,timeout=3000000,count=600000)
    except Exception:
        print('while calling',name,'PC',hex(u.reg_read(UC_ARM_REG_PC)));raise
    assert u.reg_read(UC_ARM_REG_PC)==STOP,(name,hex(u.reg_read(UC_ARM_REG_PC)))
    return u.reg_read(UC_ARM_REG_R0)
def shader_base(sh):return get(addr('shaders')+(sh-1)*4)
GXP_PATTERN={0x8b31:bytes(range(64)),0x8b30:bytes(range(100,164))}
def shader(kind,source,compiled):
    sh=call('glCreateShader',kind);base=shader_base(sh)
    assert u.mem_read(base+7,1)==b'\x01' # native is_glsl
    if compiled:
        gxp=alloc(64);u.mem_write(gxp,GXP_PATTERN[kind])
        put(base+796,gxp);put(base+800,64) # GXP program and size
    else:put(base+796,0)
    put(base+804,0) # synthetic GXP contains no uniforms
    put(base+808,string(source) if not compiled else 0)
    diag=addr('g_shader_diag')+(sh-1)*552
    put(diag,sh);put(diag+544,string(source));put(diag+548,len(source))
    return sh
def pair(compiled,vs='vertex fixture',fs='fragment fixture'):
    prog=call('glCreateProgram');v=shader(0x8b31,vs,compiled);f=shader(0x8b30,fs,compiled)
    call('glAttachShader',prog,v);call('glAttachShader',prog,f)
    return prog,v,f
def released(sh):return shader_base(sh)==0
def refs(sh):assert not released(sh);return struct.unpack('<h',u.mem_read(shader_base(sh)+788,2))[0]
def dirty(sh):return u.mem_read(shader_base(sh)+6,1)==b'\x01'
def gxp(sh):base=shader_base(sh);return bytes(u.mem_read(get(base+796),get(base+800)))
assert get(addr('glsl_sema_mode'))==2
first,v,f=pair(True)
attribute_name=string('position')
call('glBindAttribLocation',first,3,attribute_name)
call('glLinkProgram_soloader',first)
assert get(addr('shader_pair_count'))==1 and refs(v)==refs(f)==2
assert call('glGetAttribLocation',first,attribute_name)==3
call('glDeleteShader',v);call('glDeleteShader',f);call('glDeleteProgram_soloader',first)
assert refs(v)==refs(f)==1 and finishes==1
second,newv,newf=pair(False)
assert second==first and newv!=v and newf!=f
call('glBindAttribLocation',second,6,attribute_name)
call('glDeleteShader',newv);call('glDeleteShader',newf)
call('glLinkProgram_soloader',second)
assert get(addr('pvz2_pair_hits'))==1 and get(addr('shader_pair_count'))==1
assert refs(v)==refs(f)==2 and released(newv) and released(newf) and native_links==2
assert call('glGetAttribLocation',second,attribute_name)==6
out=alloc(12);call('glGetAttachedShaders',second,2,out,out+4)
assert get(out)==2 and get(out+4)==v and get(out+8)==f
call('glDeleteProgram_soloader',second)
assert refs(v)==refs(f)==1 and finishes==2
# Persistent cache: store from a compiled miss, then restore after a relaunch.
disk={}
third,dv,df=pair(True,'vertex disk','fragment disk')
call('glBindAttribLocation',third,2,attribute_name)
call('glLinkProgram_soloader',third)
assert len(disk)==1 and get(addr('shader_pair_count'))==2
(vertex_blob,fragment_blob),=disk.values()
assert vertex_blob==b'\0'*4+GXP_PATTERN[0x8b31] and fragment_blob==b'\0'*4+GXP_PATTERN[0x8b30]
call('glDeleteShader',dv);call('glDeleteShader',df);call('glDeleteProgram_soloader',third)
put(addr('shader_pair_count'),0) # relaunch: no session pairs
fourth,gv,gf=pair(False,'vertex disk','fragment disk')
call('glBindAttribLocation',fourth,5,attribute_name)
links_before=native_links;registered_before=len(registered)
call('glLinkProgram_soloader',fourth)
assert len(disk_loads)==1 and native_links==links_before+1 and len(registered)==registered_before+2
out=alloc(12);call('glGetAttachedShaders',fourth,2,out,out+4)
rv,rf=get(out+4),get(out+8)
assert get(out)==2 and rv not in (gv,gf,dv,df) and rf not in (gv,gf,dv,df)
assert gxp(rv)==GXP_PATTERN[0x8b31] and gxp(rf)==GXP_PATTERN[0x8b30]
assert refs(gv)==refs(gf)==0 and refs(rv)==refs(rf)==2 and dirty(rv) and dirty(rf)
assert get(addr('shader_pair_count'))==1 and len(disk)==1
assert call('glGetAttribLocation',fourth,attribute_name)==5
call('glDeleteShader',gv);call('glDeleteShader',gf);call('glDeleteProgram_soloader',fourth)
assert refs(rv)==refs(rf)==1
fifth,hv,hf=pair(False,'vertex disk','fragment disk')
call('glLinkProgram_soloader',fifth)
assert len(disk_loads)==1 and get(addr('pvz2_pair_hits'))==2
call('glGetAttachedShaders',fifth,2,out,out+4);assert (get(out+4),get(out+8))==(rv,rf)
print('PASS: compiled VitaGL retains deleted shaders via holder, replaces uncompiled pair, skips translator, preserves different attribute bindings, links normally, and releases game references without an extra GPU finish; a relaunch restores the serialized pair through glShaderBinary without the translator, with its own attribute bindings and owned references')
