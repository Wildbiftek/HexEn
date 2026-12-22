"""Strict validation of the two explicit resource identities; no DLL execution."""
import hashlib
import json
from pathlib import Path,PurePosixPath
import re

IDENTITIES={
    'preset-a':{'model_version':'310.8.0','model_preset':'A','resource':'WEIGHTS_HT','blocks':71,'tensors':153,
                'ends':[4,8,14,22,30,38,47,55,61,65,70]},
    'preset-b':{'model_version':'310.9.16.0','model_preset':'B','resource':'WEIGHTS_CC_SMALL_FP8','blocks':31,'tensors':77,
                'ends':[2,4,6,8,10,18,21,23,25,27,30]}}


def expected_sizes(preset):
    """Record sizes derived from pinned fused/split/ViT layouts, including tail pads."""
    small=preset=='preset-b';result={}
    def add(b,l,size,parameter='layer'):result[f'block{b}.layer{l}.{parameter}']=size
    def fused(c,up=False):
        e=c//32;ff=e*c*128+e*128*32+(c*c if c>=64 else 0)
        q=(ff+2*c*c+(16 if c==32 else 0)+4*c+(16 if c==32 else 0)) if up else ff+16+2*c+16
        return q+3*c*c+(c//32)*8192+max(16,(c//32)*4)+c*c+2*c
    last=30 if small else 70
    split=set(range(9,11))|set(range(20,22)) if small else set(range(23,31))|set(range(40,48))
    vit=set(range(11,19)) if small else set(range(31,39))
    decoder=19 if small else 39
    final=10 if small else 30
    downs={2:32,4:64,6:128,8:256} if small else {4:32,8:64,14:128,22:256}
    ups={22:256,24:128,26:64,28:32} if small else {48:256,56:128,62:64,66:32}
    for b in range(last+1):
        if b==0:add(b,0,21696)
        elif b==last:add(b,0,21808);add(b,0,2,'blend_scale')
        elif b in vit:
            for l,size in enumerate([4194304+16,4194304+2048,128+3*1024**2,2,1024**2+2048]):add(b,l,size)
        elif b==decoder:add(b,0,1024*512+1024)
        elif b in split:
            for l,size in enumerate([512**2+8*2*64*256,512**2+1024,3*512**2+16*8192+64,512**2+1024]):add(b,l,size)
            if b==final:add(b,4,512*1024+16)
        else:
            if small:c=32 if b<=2 or b>=28 else 64 if b<=4 or b>=26 else 128 if b<=6 or b>=24 else 256
            else:c=32 if b<=4 or b>=66 else 64 if b<=8 or b>=62 else 128 if b<=14 or b>=56 else 256
            add(b,0,fused(c,b in ups)+(2*c*c+(16 if c==32 else 0) if b in downs else 16))
    return result


def validate(directory,preset,manifest_sha256=None):
    ident=IDENTITIES[preset];root=Path(directory).resolve()
    raw=(root/'manifest.json').read_bytes();digest=hashlib.sha256(raw).hexdigest()
    if manifest_sha256 and digest!=manifest_sha256.lower():raise ValueError('manifest SHA256 mismatch')
    m=json.loads(raw)
    if m['totals']['blockCount']!=ident['blocks'] or len(m['tensors'])!=ident['tensors'] or m['totals']['tensorCount']!=ident['tensors']:
        raise ValueError('wrong model topology/tensor count')
    if m['source']['resource']!=ident['resource']:raise ValueError('resource/preset identity mismatch')
    if 'identity' in m:
        id_obj = m['identity']
        if any(id_obj.get(k) != ident[k] for k in ('model_preset', 'resource')):
            raise ValueError('manifest identity disagrees with selected model')
        mv = id_obj.get('model_version')
        allow_unknown = (m.get('source', {}).get('resourceSha256Known') is False and isinstance(mv, str) and mv.startswith('unknown'))
        if mv != ident['model_version'] and not allow_unknown:
            raise ValueError('manifest identity disagrees with selected model')
    if len(m['stages'])!=11:raise ValueError('expected eleven encoder/bottleneck/decoder stage files')
    expected=expected_sizes(preset)
    if len(expected)!=ident['tensors']:raise AssertionError('internal tensor schema incomplete')
    stages={};coverage={};stage_report=[]
    for s in m['stages']:
        file=s['file'];rel=PurePosixPath(file)
        if not isinstance(file,str) or not file or rel.is_absolute() or any(x in file for x in ('\\',':')) or any(x in ('.','..') for x in file.split('/')):
            raise ValueError('unsafe stage path')
        path=(root/'model'/file).resolve()
        if not path.is_relative_to(root/'model'):raise ValueError('stage escapes model directory')
        if s['id'] in stages:raise ValueError('duplicate stage ID')
        data=path.read_bytes();sha=hashlib.sha256(data).hexdigest()
        if len(data)!=s['packedByteLength'] or sha!=s['sha256']:raise ValueError('stage length/hash mismatch')
        stages[s['id']]=data;coverage[s['id']]=[]
        stage_report.append({'id':s['id'],'file':file,'bytes':len(data),'sha256':sha})
    names=set();blocks=set();tensor_report=[]
    for t in m['tensors']:
        name=t['name'];match=re.fullmatch(r'block(\d+)\.layer(\d+)\.(layer|blend_scale)',name)
        if not match or name in names or name not in expected:raise ValueError('invalid/duplicate/unexpected tensor name')
        b,l=int(match[1]),int(match[2])
        if (b,l,match[3])!=(t['block'],t['layer'],t['parameter']):raise ValueError('tensor name and metadata disagree')
        if t['byteLength']!=expected[name]:raise ValueError(f'{name}: expected {expected[name]} bytes, got {t["byteLength"]}')
        stage=next(i for i,end in enumerate(ident['ends']) if b<=end)
        if t['stage']!=f'stage-{stage}':raise ValueError('tensor assigned to wrong stage')
        start=t['stageOffset'];end=start+t['byteLength'];data=stages[t['stage']]
        if type(start) is not int or start<0 or end>len(data):raise ValueError('tensor bounds')
        coverage[t['stage']].append((start,end));names.add(name);blocks.add(b)
        tensor_report.append({'name':name,'bytes':t['byteLength'],'sha256':hashlib.sha256(data[start:end]).hexdigest()})
    if names!=set(expected) or blocks!=set(range(ident['blocks'])):raise ValueError('missing tensor or block')
    for stage,ranges in coverage.items():
        cursor=0
        for start,end in sorted(ranges):
            if start!=cursor:raise ValueError('overlapping tensors or unaccounted stage bytes')
            cursor=end
        if cursor!=len(stages[stage]):raise ValueError('stage has unaccounted trailing bytes')
    total=sum(len(b) for b in stages.values())
    if total!=m['totals']['packedByteLength']:raise ValueError('manifest total byte count mismatch')
    return {'status':'validated_structure_and_hashes','preset':preset,'identity':ident,'manifest_sha256':digest,
            'payload_bytes':total,'stages':stage_report,'tensors':tensor_report,
            'native_numerical_parity_tested':False,'image_quality_tested':False}


class StageView:
    def __init__(self,directory,preset,manifest_sha256=None):
        self.report=validate(directory,preset,manifest_sha256)
        root=Path(directory).resolve();manifest=json.loads((root/'manifest.json').read_text())
        stages={}
        for s in manifest['stages']:
            data=(root/'model'/s['file']).read_bytes()
            if hashlib.sha256(data).hexdigest()!=s['sha256']:raise ValueError('stage changed during load')
            stages[s['id']]=data
        self.tensors={t['name']:memoryview(stages[t['stage']])[t['stageOffset']:t['stageOffset']+t['byteLength']] for t in manifest['tensors']}

    def tensor(self,block,layer=0,parameter='layer'):
        return self.tensors[f'block{block}.layer{layer}.{parameter}']
