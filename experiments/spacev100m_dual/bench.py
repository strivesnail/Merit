from pathlib import Path
import datetime, hashlib, json, os, struct
import numpy as np
from cache_control import prefixed_files

root=Path('/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1')
archive=Path('/mnt/nvme2/spacev100m_500kx10_four_baselines_t10_20261124.HxZCk4')
repo=Path('/home/jianz/workload/code/Merit')
manifest=json.loads((archive/'manifest.json').read_text())
w=manifest['workload']; query=Path(w['query_file']);base=Path('/mnt/nvme2/spacev100m/base.100M.i8bin')
modes=['pipeann_nc','pipeann_lru','diskann_nc','diskann_lru','starling','margo']
points=[(m,l) for l in [32,16,64,128,256] for m in modes]+[(m,512) if m not in ['starling','margo'] else (m,10) for m in modes]
assert len(set(points))==36
def stamp():return datetime.datetime.now(datetime.timezone.utc).isoformat()
def save(p,data):
 tmp=p.with_suffix(p.suffix+'.tmp');tmp.write_text(json.dumps(data,indent=2)+'\n');os.replace(tmp,p)
def sha(p):
 with Path(p).open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()
def flag(c,k,v=None):
 i=c.index(k)+1
 if v is not None:c[i]=str(v)
 return c[i]
def setup(mode,L,d):
 family=mode.replace('_nc','_lru')
 template=next(archive.glob(f'runs/*_{family}_L32/attempt1/command.json'))
 ref=json.loads(template.read_text());c=list(ref['command']);e=dict(ref['environment']);pipe=mode.startswith('pipeann')
 if mode.endswith('_nc'):
  e={k:v for k,v in e.items() if k.startswith(('LD_LIBRARY','OMP_','MKL_','OPENBLAS_'))}
  e.update(NEIGHBORCACHE_QUERY_CPUS='0,1,2,3,4,5,6,7,8,9',NEIGHBORCACHE_THREADS='10',NEIGHBORCACHE_BG_CPUS='20-23',NEIGHBORCACHE_DCACHE_WRITER_THREADS='4',NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES='3200',NEIGHBORCACHE_NCACHE_CAP_NODES='368535' if pipe else '765308')
  c[2]='0-9,20-23'
  if pipe:
   c[3]='/tmp/merit-pipeann-lru-build/tests/search_disk_index'
   e.update(PIPEANN_NMD='1',NEIGHBORCACHE_BACKEND_LIBRARY=str(repo/'neighborcache_backend/build/libneighborcache_backend.so'))
  else:
   c[3]=str(repo/'diskann/build/apps/search_disk_index')
   i=c.index('--neighborcache_memory_runtime_admit');del c[i:i+2]
   c+=['--enable_query_sector_cache','true']
 else:
  assert sha(c[3])==ref['binary_sha256'], template
  if ref.get('backend_sha256'):assert sha(e['NEIGHBORCACHE_BACKEND_LIBRARY'])==ref['backend_sha256']
 if pipe:
  assert c[6:8]==['10','8'] and c[-2]=='10'
  c[-1]=str(L);e.update(PIPEANN_DUMP=str(d/'result'),PIPEANN_NMD_PATH=str(d/'cache'),NEIGHBORCACHE_BACKEND_REPORT='1')
  idx=c[5];out=d/f'result.L{L}'
 else:
  flag(c,'--result_path',d/'result');flag(c,'--search_list' if mode.startswith('diskann') else '-L',L)
  idx=flag(c,'--index_path_prefix');out=d/f'result_{L}_idx_uint32.bin'
 assert str(query) in c
 files=prefixed_files(idx)+[query,Path(flag(c,'--disk_file_path') if '--disk_file_path' in c else idx+'_disk.index')]
 if '--mem_index_path' in c:files+=prefixed_files(flag(c,'--mem_index_path'))
 if pipe:files+=list(Path(idx).parent.glob('_index*'))
 assert all(x.stat().st_dev==root.stat().st_dev for x in [query,Path(flag(c,'--disk_file_path') if '--disk_file_path' in c else idx+'_disk.index')])
 files=[p for p in files if p.is_file() and p.stat().st_dev==root.stat().st_dev]
 save(d/'command.json',dict(command=c,environment=e,source=str(template),binary_sha256=sha(c[3]),backend_sha256=sha(e['NEIGHBORCACHE_BACKEND_LIBRARY']) if 'NEIGHBORCACHE_BACKEND_LIBRARY' in e else None))
 return c,e,files,out
def vectors(p):
 n,dim=struct.unpack('<II',Path(p).open('rb').read(8));return np.memmap(p,mode='r',dtype='i1',offset=8,shape=(n,dim))
def truth():
 assert sha(query)==w['sha256'] and sha(w['source_queries'])==w['source_sha256']
 order=np.repeat(np.arange(500000,dtype='u4'),10);np.random.default_rng(w['seed']).shuffle(order)
 uq=vectors(w['source_queries']);q=vectors(query)
 for i in range(0,len(q),100000):assert np.array_equal(q[i:i+100000],uq[order[i:i+100000]])
 return np.concatenate([np.load(archive/f'gt_half{x}.npz')['distances'][:,-1] for x in (0,1)])[order]
def score(out,threshold):
 q=vectors(query)
 with out.open('rb') as f:assert struct.unpack('<II',f.read(8))==(5000000,10)
 assert out.stat().st_size==200000008
 ids=np.memmap(out,mode='r',dtype='<u4',offset=8,shape=(5000000,10));b=vectors(base);hits=0
 for i in range(0,len(ids),5000):
  a=ids[i:i+5000];assert a.max()<len(b) and np.all(np.diff(np.sort(a,axis=1).astype('i8'))>0)
  dif=b[a].astype('i4')-q[i:i+len(a),None,:].astype('i4')
  hits+=np.count_nonzero((dif*dif).sum(axis=2,dtype='i4')<=threshold[i:i+len(a),None])
 return hits/ids.size
