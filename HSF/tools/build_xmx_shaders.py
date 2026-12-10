# Compiles shaders/xemfg.hlsl into src/xmx_shaders.inc: the eight programs HSF brings itself for XeMFG's 3x to 6x (src/xmx_model.cpp).
# Usage: python tools\build_xmx_shaders.py [folder to also save each program in, by key]
# Needs dxc.exe and dxil.dll from the Windows SDK (dxil.dll signs the programs: D3D12 refuses unsigned ones).
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DXC = r'C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\dxc.exe'
# Decoder key, root signature version, what the program is.
PROGRAMS = [
    ('3461420893142609508058', '1_0', ['UPSCALE_CONVOLUTION', 'WORDS=56', 'CHANNELS=3', 'SUM_BITS=17']),
    ('346228873022202761969', '1_0', ['UPSCALE_CONVOLUTION', 'WORDS=16', 'CHANNELS=2', 'SUM_BITS=16']),
    ('34811228111448562003997', '1_1', ['WARP_BYTES']),
    ('3523094507705513878191', '1_1', ['ADD_PREVIOUS', 'VALUE_SCALE=0.223516479']),
    ('3524380691093124776041', '1_1', ['VALUE_SCALE=0.14432156']),
    ('3538061477285680095061', '1_1', ['RESIZE_HALVES', 'VALUE_SCALE=8.0']),
    ('3538061481683726607905', '1_1', ['RESIZE_HALVES', 'VALUE_SCALE=4.0']),
    ('3538061483882749864327', '1_1', ['RESIZE_HALVES', 'VALUE_SCALE=2.0']),
]

blob, rows = b'', []
with tempfile.TemporaryDirectory() as folder:
    for key, signature, defines in PROGRAMS:
        out = os.path.join(folder, key)
        command = [DXC, '-nologo', '-T', 'cs_6_4', '-E', 'Main', '-O3', '-WX', '-Qstrip_debug', '-Qstrip_reflect', '-force-rootsig-ver', 'rootsig_' + signature,
                   '-Fo', out, os.path.join(ROOT, 'shaders', 'xemfg.hlsl')]
        for define in defines:
            command += ['-D', define]
        done = subprocess.run(command, capture_output=True, text=True)
        if done.returncode != 0:
            sys.exit(f'{key}: {done.stderr}')
        program = open(out, 'rb').read()
        if program[4:20] == bytes(16):
            sys.exit(f'{key}: not signed (dxil.dll missing next to dxc.exe?)')
        if len(sys.argv) > 1:
            os.makedirs(sys.argv[1], exist_ok=True)
            open(os.path.join(sys.argv[1], key), 'wb').write(program)
        rows.append(f'    {{"{key}", {len(blob)}, {len(program)}}},  // {" ".join(defines)}')
        blob += program

words = [int.from_bytes(blob[i:i + 4], 'little') for i in range(0, len(blob), 4)]
lines = ['    ' + ' '.join('0x%08x,' % w for w in words[i:i + 12]) for i in range(0, len(words), 12)]
text = ('// Made by tools/build_xmx_shaders.py from shaders/xemfg.hlsl; do not edit. HSF\'s own programs for XeMFG\'s 3x to 6x.\n'
        'constexpr uint32_t kOwnPrograms[] = {\n' + '\n'.join(lines) + '\n};\n\n'
        'struct OwnRow {\n  const char* key;     // the decoder key XeFG asks for\n  uint32_t at, size;   // bytes in kOwnPrograms\n};\n'
        'constexpr OwnRow kOwnTable[] = {\n' + '\n'.join(rows) + '\n};\n')
open(os.path.join(ROOT, 'src', 'xmx_shaders.inc'), 'w', newline='\n').write(text)
print(len(rows), 'programs,', len(blob), 'bytes')
