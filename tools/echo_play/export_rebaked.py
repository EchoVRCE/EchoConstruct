"""export_rebaked.py <a.kfclvl> <b.kfclvl>: per resource type, the adds rows of export A
(after a bake) and B (after edit, save, reopen, Export). B passes when its lightmap rows (CGLightMap and
the GI/occlusion textures it names) exist and differ from A's: a fresh bake, neither stock nor A's."""
import json
import os
import sys
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_kfclvl import rad_hash, hex16  # noqa: E402


def rows(path):
    with zipfile.ZipFile(path) as z:
        manifest = json.loads(z.read('manifest.json').decode('utf-8'))
    return {(r['type'], r['name']): r['sha256'] for r in (manifest['adds'] or {'rows': []})['rows']}


# The texels live in the GPU stream rows (cgtextureresourceWin10gpu); the header rows only carry size and
# format, so a re-bake of the same layout leaves them byte-identical.
names = ['CGLightMapResourceWin10', 'CTextureResourceWin10', 'cgtextureresourceWin10', 'cgtextureresourceWin10gpu',
         'CStaticInstancesResourceWin10', 'CGLightMapUVResourceWin10']
type_name = {hex16(rad_hash(n)): n for n in names}
a, b = rows(sys.argv[1]), rows(sys.argv[2])
types = sorted({t for t, _ in a} | {t for t, _ in b})
lightmap_changed = 0
lightmap_rows_b = 0
for t in types:
    ka = {k for k in a if k[0] == t}
    kb = {k for k in b if k[0] == t}
    changed = sum(1 for k in ka & kb if a[k] != b[k])
    label = type_name.get(t, t)
    print('%-34s A=%4d B=%4d only_B=%3d only_A=%3d changed=%3d' % (label, len(ka), len(kb), len(kb - ka), len(ka - kb), changed))
    if label.lower().startswith(('cglightmap', 'ctexture', 'cgtexture')):
        lightmap_rows_b += len(kb)
        lightmap_changed += changed + len(kb - ka)
ok = lightmap_rows_b > 0 and lightmap_changed > 0
print('%s: B carries %d lightmap/texture rows, %d new or changed vs A' % ('PASS' if ok else 'FAIL', lightmap_rows_b, lightmap_changed))
sys.exit(0 if ok else 1)
