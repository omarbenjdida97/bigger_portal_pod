from pathlib import Path
import zipfile, hashlib, tomllib
root=Path(__file__).resolve().parents[1]
manifest=tomllib.loads((root/'mod.toml').read_text())
files=['mod.toml','README.md','CHANGELOG.md','LICENSE','SDK-LICENSE']+[f'bin/{p}/mod.{e}' for p,e in [('windows-x64','dll'),('linux-x64','so'),('linux-arm64','so'),('android-arm64','so'),('macos-arm64','dylib')]]
for f in files:
    assert (root/f).stat().st_size>0, f
out=root/'dist'/f"{manifest['id']}-{manifest['version']}.pkmod"
out.parent.mkdir(exist_ok=True)
with zipfile.ZipFile(out,'w',zipfile.ZIP_DEFLATED) as z:
    for f in files:z.write(root/f,f)
with zipfile.ZipFile(out) as z:assert z.testzip() is None and set(z.namelist())==set(files)
(out.parent/'SHA256SUMS.txt').write_text(hashlib.sha256(out.read_bytes()).hexdigest()+'  '+out.name+'\n')
