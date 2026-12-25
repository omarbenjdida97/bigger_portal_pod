import hashlib, os, pathlib, platform, shutil, subprocess, sys
root=pathlib.Path(__file__).resolve().parents[1]
os.chdir(root)
p=sys.argv[1]
arch={'windows-x64':'mod.dll','linux-x64':'mod.so','linux-arm64':'mod.so','android-arm64':'mod.so','macos-arm64':'mod.dylib'}
out=root/'bin'/p/arch[p]; out.parent.mkdir(parents=True,exist_ok=True)
if p=='windows-x64':
    src=root/'validated/windows-x64/mod.dll'
    assert hashlib.sha256(src.read_bytes()).hexdigest()=='dfbe90e364932bb6a6ca0150a88e4a509e0a8f1eaa740b6ee2f4a2b18bff1e71'
    shutil.copyfile(src,out)
else:
    flags=['-std=c11','-D_POSIX_C_SOURCE=200809L','-O2','-Wall','-Wextra','-Werror','-Iinclude','-fPIC','-fvisibility=hidden']
    if p=='android-arm64':
        ndk=os.environ.get('ANDROID_NDK_LATEST_HOME') or os.environ['ANDROID_NDK_HOME']
        cc=str(pathlib.Path(ndk)/'toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang')
        flags+=['-mno-outline-atomics']
    else:
        cc='clang' if p=='macos-arm64' else 'cc'
        assert platform.machine() in ({'aarch64','arm64'} if p.endswith('arm64') else {'x86_64','AMD64'})
    flags+=['-arch','arm64','-mmacosx-version-min=11.0','-dynamiclib','-Wl,-undefined,error'] if p=='macos-arm64' else ['-shared','-Wl,--no-undefined']
    subprocess.run([cc,*flags,'src/mod.c','-o',str(out)],check=True)
    if p=='macos-arm64':
        subprocess.run(['codesign','--force','--sign','-',str(out)],check=True)
        subprocess.run(['codesign','--verify','--strict',str(out)],check=True)
