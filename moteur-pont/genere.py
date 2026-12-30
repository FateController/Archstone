# Generates build.ninja for the Vulkan engine bridge (moteur-pont) linking against the core build and moteur.
import glob
import os
import re

HERE = os.path.dirname(os.path.abspath(__file__)).replace('\\', '/')
REPO = os.path.dirname(HERE).replace('\\', '/')
MSYS2 = os.environ.get('ARCHSTONE_MSYS2', 'C:/msys64').replace('\\', '/')
CORE_BUILD = os.environ.get('ARCHSTONE_CORE_BUILD', f'{REPO}/build/core').replace('\\', '/')
MOTEUR_BUILD = os.environ.get('ARCHSTONE_MOTEUR_BUILD', f'{REPO}/build/moteur').replace('\\', '/')
WORK_DIR = os.environ.get('ARCHSTONE_WORK_DIR', f'{REPO}/build/pont').replace('\\', '/')

os.makedirs(WORK_DIR, exist_ok=True)
s = open(f'{CORE_BUILD}/build.ninja', encoding='utf-8', errors='replace').read()


def bloc(t):
    i = s.find(t)
    assert i >= 0, f'Missing build rule in core build.ninja: {t}'
    return s[i:s.find('\n\n', i)]


def var(b, n):
    return re.search(r'^  ' + n + r' = (.*)$', b, re.M).group(1)


sortie = [
    'ninja_required_version = 1.10',
    f'cxx = {MSYS2}/ucrt64/bin/c++.exe',
    f'clang = {MSYS2}/clang64/bin/clang++.exe',
    'rule cc\n  depfile = $out.d\n  deps = gcc\n  command = $clang $drapeaux -MD -MF $out.d -c $in -o $out\n  description = $in',
    'rule gcc\n  depfile = $out.d\n  deps = gcc\n  command = $cxx $drapeaux -MD -MF $out.d -c $in -o $out\n  description = $in',
    'rule lien\n  command = $cxx $drapeaux -o $out -Wl,--out-implib,$implib @$out.rsp\n  rspfile = $out.rsp\n  rspfile_content = $in $libs\n  description = lien $out',
    f'rule lien_lld\n  command = $clang --target=x86_64-w64-windows-gnu --sysroot={MSYS2}/ucrt64 -stdlib=libstdc++ --rtlib=libgcc -fuse-ld=lld $drapeaux -o $out -Wl,--out-implib,$implib @$out.rsp\n  rspfile = $out.rsp\n  rspfile_content = $in $libs\n  description = lien_lld $out',
]


def inc(i):
    items = [x for x in re.findall(r'-I\S+|-isystem \S+', i)]
    garde = [
        x for x in items
        if not re.search(
            r'ArchstoneGPU$|ArchstoneBridge/include|ArchstoneGPU/generated|Vulkan-Headers|VulkanMemoryAllocator|SPIRV-Headers|/3rdparty/fmt/|/core/libs$|/magic_enum',
            x,
        )
    ]
    neuf = [
        f'-I{HERE}/include',
        f'-I{REPO}/moteur',
        f'-I{REPO}/moteur/local',
        f'-I{REPO}/moteur/contrat',
        f'-I{MOTEUR_BUILD}',
        f'-I{REPO}/core/libs',
    ]
    tp = [
        f'-isystem {REPO}/tp/{x}'
        for x in ('Vulkan-Headers/include', 'VulkanMemoryAllocator/include', 'SPIRV-Headers/include')
    ]
    s3 = [
        f'-isystem {REPO}/3rdparty/{x}'
        for x in ('magic_enum/include', 'magic_enum/include/magic_enum', 'fmt/include')
    ]
    return ' '.join(neuf + tp + s3 + garde)


b = bloc('ArchstoneBridge/src/EntryGpu.cpp.obj: ')
dr = (
    ' '.join([
        var(b, 'DEFINES'),
        '-DKytyShim=ArchShim -DNOMINMAX -DKYTY_LOCAL_VULKAN_RECORDING=1 -DKYTY_LOCAL_NATIVE_RESOURCES=1',
        var(b, 'FLAGS'),
        inc(var(b, 'INCLUDES')),
    ])
    .replace('-fno-extern-tls-init', '')
    .replace('-fzero-init-padding-bits=all', '')
    + f' -include {REPO}/moteur/contrat/VerrousWindows.hpp --target=x86_64-w64-windows-gnu --sysroot={MSYS2}/ucrt64 -stdlib=libstdc++ -fno-emulated-tls -fno-zero-initialized-in-bss -g -fno-omit-frame-pointer -Wno-everything'
)
GCC = {'SystemContent'}
drg = ' '.join([var(b, 'DEFINES'), '-DKytyShim=ArchShim -DNOMINMAX', var(b, 'FLAGS'), inc(var(b, 'INCLUDES'))])

objs = {}
for f in sorted(glob.glob(f'{HERE}/src/*.cpp')):
    n = os.path.basename(f)[:-4]
    if n.endswith('Tests'):
        continue
    objs[n] = f'pont/obj/{n}.obj'
    src_path = f.replace('\\', '/').replace(':', '$:')
    sortie.append(
        f'build {objs[n]}: ' + ('gcc' if n in GCC else 'cc') + f' {src_path}\n  drapeaux = ' + (drg if n in GCC else dr)
    )

sortie.append('build pont: phony ' + ' '.join(objs.values()) + '\ndefault pont')

# --- libSceAgcDriver.prx: core objects + new bridge + Vulkan engine
b = bloc('build core/libs/libs/unpatched/libSceAgcDriver.prx ')
tete = b.split('\n')[0]
src = tete[tete.index('_Release ') + 9:].split(' | ')[0].split()


def abs_(x):
    return x if x.startswith('-') or ':' in x else f'{CORE_BUILD}/{x}'


autres = [
    abs_(x) for x in src
    if 'ArchstoneBridge' not in x
    and not re.search(r'/(vpWrap|residentCtrPrinter|phaseProf|pipeFast|FrameRecorder|FrameCapture)\.cpp', x)
]
libs = [abs_(x) for x in var(b, 'LINK_LIBRARIES').split() if 'ArchstoneGPU' not in x]
moteur = [
    f'{MOTEUR_BUILD}/libmoteur.a',
    f'{MOTEUR_BUILD}/libffx.a',
    f'{MOTEUR_BUILD}/tp/fmt/libfmt.a',
    f'{MOTEUR_BUILD}/tp/xxHash/libxxhash.a',
    f'{MOTEUR_BUILD}/tp/zstd/lib/libzstd.a',
    f'{CORE_BUILD}/core/ArchstoneGPU/3rdparty/tracy/libTracyClient.a',
]
if os.environ.get('KYTY_ENABLE_SPIRV_TOOLS') == '1':
    moteur.extend([
        f'{MOTEUR_BUILD}/tp/SPIRV-Tools/source/opt/libSPIRV-Tools-opt.a',
        f'{MOTEUR_BUILD}/tp/SPIRV-Tools/source/libSPIRV-Tools.a',
    ])
sortie.append(
    'build pont/sortie/libSceAgcDriver.prx: lien_lld '
    + ' '.join(objs.values())
    + ' '
    + ' '.join(x.replace(':', '$:') for x in autres)
    + ' | '
    + ' '.join(x.replace(':', '$:') for x in moteur)
    + '\n  implib = pont/sortie/libSceAgcDriver.dll.a\n  drapeaux = -O3 '
    + var(b, 'LINK_FLAGS').replace('-Wl,--undefined=SDL_ShowMessageBox', '-Wl,--undefined=SDL_ShowMessageBox -Wl,--gc-sections')
    + '\n  libs = -Wl,--start-group '
    + ' '.join(moteur + libs)
    + ' -lsynchronization -ldxgi -ld3d11 -ld3d12 -ldwmapi -lntdll -liphlpapi -lpdh -lbcrypt -lshlwapi -lcfgmgr32 -lsetupapi -lhid -lwintrust -lcrypt32 -lavrt -lpowrprof -lpsapi -Wl,--end-group'
)

# --- Preparation variant of libSceAgcDriver.prx (KYTY_STATIC_PRECOMPILE)
mb = open(f'{MOTEUR_BUILD}/build.ninja', encoding='utf-8', errors='replace').read()
i = mb.index('pipeline/pipelineCache.cpp.obj: ')
mb = mb[i:mb.find('\n\n', i)]
drm = (
    ' '.join(var(mb, x) for x in ('DEFINES', 'FLAGS', 'INCLUDES')).replace('-I..', f'-I{REPO}')
    + f' -DKYTY_STATIC_PRECOMPILE=1 --target=x86_64-w64-windows-gnu --sysroot={MSYS2}/ucrt64 -Wno-everything'
)
pc_src = f'{REPO}/moteur/graphics/host_gpu/renderer/pipeline/pipelineCache.cpp'.replace(':', '$:')
pre_src = f'{HERE}/src/Precompile.cpp'.replace(':', '$:')
sortie.append(f'build pont/obj/prep-pipelineCache.obj: cc {pc_src}\n  drapeaux = {drm}')
sortie.append(f'build pont/obj/prep-Precompile.obj: cc {pre_src}\n  drapeaux = {dr} -DKYTY_STATIC_PRECOMPILE=1')
L = next(x for x in sortie if x.startswith('build pont/sortie/libSceAgcDriver.prx:'))
sortie.append(
    L.replace('pont/sortie/', 'pont/sortie/prep/').replace(
        'pont/obj/Precompile.obj', 'pont/obj/prep-Precompile.obj pont/obj/prep-pipelineCache.obj'
    )
)

# --- libSceAgc.prx: bridge overrides
b2 = bloc('build core/libs/libs/unpatched/libSceAgc.prx ')
t2 = b2.split('\n')[0]
src2 = t2[t2.index('_Release ') + 9:].split(' | ')[0].split()
neufs = {
    'PacketInfo': 'Misc/src/PacketInfo',
    'GsPrimPayload': 'Shader/src/GsPrimPayload',
    'Packet': 'Command/src/Packet',
    'DrawIndexed': 'DcbDraw/src/DrawIndexed',
    'QueueEndOfPipeAction': 'Patch/src/QueueEndOfPipeAction',
    'WaitRegMem': 'Patch/src/WaitRegMem',
}
for n, c in neufs.items():
    bb = bloc(f'libSceAgc.dir/{c}.cpp.obj: ')
    agc_src = f'{HERE}/agc/{n}.cpp'.replace(':', '$:')
    sortie.append(
        f'build agc/obj/{n}.obj: gcc {agc_src}\n  drapeaux = '
        + ' '.join([var(bb, 'DEFINES') if '  DEFINES' in bb else '', var(bb, 'FLAGS'), var(bb, 'INCLUDES')])
    )
r2 = [abs_(x) for x in src2 if not any(c + '.cpp' in x for c in neufs.values())]
assert len(r2) == len(src2) - 6
sortie.append(
    'build agc/sortie/libSceAgc.prx: lien '
    + ' '.join(f'agc/obj/{n}.obj' for n in neufs)
    + ' '
    + ' '.join(x.replace(':', '$:') for x in r2)
    + '\n  implib = agc/sortie/libSceAgc.dll.a\n  drapeaux = -O3 '
    + var(b2, 'LINK_FLAGS')
    + '\n  libs = '
    + ' '.join(abs_(x) for x in var(b2, 'LINK_LIBRARIES').split())
)

# --- libScePsml.prx: super-resolution packet bridge
b3 = bloc('build core/libs/libs/unpatched/libScePsml.prx ')
t3 = b3.split('\n')[0]
src3 = t3[t3.index('_Release ') + 9:].split(' | ')[0].split()
for n in ('Export', 'PssrPacket'):
    bb = bloc(f'libScePsml.dir/__/libScePsml_debug/{n}.cpp.obj: ')
    psml_src = f'{HERE}/psml/{n}.cpp'.replace(':', '$:')
    sortie.append(
        f'build psml/obj/{n}.obj: gcc {psml_src}\n  drapeaux = '
        + ' '.join([var(bb, 'DEFINES') if '  DEFINES' in bb else '', var(bb, 'FLAGS'), var(bb, 'INCLUDES')])
    )
r3 = [abs_(x) for x in src3 if 'libScePsml_debug/' not in x]
assert len(r3) == len(src3) - 2
sortie.append(
    'build psml/sortie/libScePsml.prx: lien psml/obj/Export.obj psml/obj/PssrPacket.obj '
    + ' '.join(x.replace(':', '$:') for x in r3)
    + '\n  implib = psml/sortie/libScePsml.dll.a\n  drapeaux = -O3 '
    + var(b3, 'LINK_FLAGS')
    + '\n  libs = '
    + ' '.join(abs_(x) for x in var(b3, 'LINK_LIBRARIES').split())
)

sortie.append('build agc: phony pont/sortie/libSceAgcDriver.prx agc/sortie/libSceAgc.prx psml/sortie/libScePsml.prx')
out_file = f'{WORK_DIR}/build.ninja'
open(out_file, 'w', newline='\n').write('\n\n'.join(sortie) + '\n')
print(f'{len(objs)} bridge files -> {out_file}')
