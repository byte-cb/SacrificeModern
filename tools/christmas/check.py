"""check.py DIR: lists each prop's size, attributes and first colours, and fails when one has no vertex colours."""
import json, struct, sys
from pathlib import Path
for f in sorted(Path(sys.argv[1]).glob('*.glb')):
    d = f.read_bytes(); n = struct.unpack('<I', d[12:16])[0]; j = json.loads(d[20:20 + n])
    for p in j['meshes'][0]['primitives']:
        a = p['attributes']; pos = j['accessors'][a['POSITION']]; c = j['accessors'][a['COLOR_0']]
        v = j['bufferViews'][c['bufferView']]; o = 28 + n + v.get('byteOffset', 0)
        kind = {5121: '4B', 5123: '4H', 5126: '4f'}[c['componentType']]
        print(f.stem, pos['count'], 'verts', [round(x, 2) for x in pos['min']], [round(x, 2) for x in pos['max']], sorted(a),
              c['type'], c['componentType'], c.get('normalized'), struct.unpack_from('<' + kind, d, o), [m['name'] for m in j['materials']])
