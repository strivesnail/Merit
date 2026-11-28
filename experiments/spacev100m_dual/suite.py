import csv,fcntl,hashlib,json,os,re,subprocess,traceback
from pathlib import Path
import numpy as np
import bench
from cache_control import clear_files
root=Path(__file__).resolve().parent
prior=Path('/mnt/nvme2/merit-diskann-dual-L256-8481c0mk')
mounts=[Path('/mnt/nvme0'),Path('/mnt/nvme2')]
ledger=Path('/home/jianz/workload/code/Merit/experiments/neighborcache_alignment/EXPERIMENTS.md')
oddroot=Path('/mnt/nvme0')/root.name
native=Path('/mnt/nvme2/merit-io-diagnosis-full/stripe-build/graph-verified.json')
idxdir=Path('/mnt/nvme2/spacev100m/five_scheme_W8_20261105')
def log_trim(path):
 with path.open('x') as f:
  for mount in mounts:
   cmd=['sudo','-n','/usr/sbin/fstrim','--verbose','--',str(mount)]
   start=bench.stamp(); t=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
   f.write(f'{start} {cmd} end={bench.stamp()} exit={t.returncode}\n{t.stdout}\n');f.flush();os.fsync(f.fileno());t.check_returncode()
def stripe_devices():
 mounts=[('/mnt/nvme2','e50e615d-cac2-4f7d-9c13-ebbd9707e8cd'),('/mnt/nvme0','f06b9c5f-fce6-48fa-901c-28ee0351fad9')]
 devices=[]
 for mount,uuid in mounts:
  dev=Path(mount).stat().st_dev
  assert os.path.ismount(mount) and dev==(Path('/dev/disk/by-uuid')/uuid).stat().st_rdev,mount
  devices.append(Path(f'/sys/dev/block/{os.major(dev)}:{os.minor(dev)}').resolve(strict=True).name)
 assert len(set(devices))==2
 return devices
def device_stats():
 return {dev:list(map(int,(Path('/sys/class/block')/dev/'stat').read_text().split())) for dev in stripe_devices()}
def results():
 return [json.loads(p.read_text()) for p in sorted(root.glob('runs/*/attempt*/result.json'))]
def state(name,**extra):
 bench.save(root/'status.json',dict(state=name,updated=bench.stamp(),completed=len(results()),total=36,**extra))
def note(message):
 with ledger.open('a') as f:f.write('\n'+message+'\n')
def render():
 import matplotlib;matplotlib.use('Agg')
 import matplotlib.pyplot as plt
 from matplotlib.ticker import PercentFormatter,StrMethodFormatter,MaxNLocator
 r=results()
 if not r:return
 cols=['mode','L','recall_at_10','qps','reads_per_query','mean_us','p99_us','p999_us','read_bytes_even','read_bytes_odd','d_writes_even','d_writes_odd','result_sha256','attempt']
 with (root/'curves.tmp').open('w') as f:
  w=csv.DictWriter(f,fieldnames=cols,extrasaction='ignore');w.writeheader();w.writerows(r)
 (root/'curves.tmp').replace(root/'curves.csv')
 styles=[('diskann_lru','DiskANN+LRU','#282828','o'),('diskann_nc','DiskANN+NC','#282828','o'),('pipeann_lru','PipeANN+LRU','#cf3b32','v'),('pipeann_nc','PipeANN+NC','#cf3b32','v'),('starling','Starling','#086cad','^'),('margo','MARGO','#00856b','D')]
 plt.rcParams.update({'font.size':16,'axes.spines.top':False,'axes.spines.right':False,'pdf.fonttype':42})
 fig,(a,b)=plt.subplots(2,1,figsize=(10,9.5),sharex=True)
 for m,name,color,mark in styles:
  vals=sorted((v for v in r if v['mode']==m),key=lambda v:v['recall_at_10'])
  if not vals:continue
  for ax,y in ((a,'qps'),(b,'reads_per_query')):
   ax.plot([v['recall_at_10'] for v in vals],[v[y] for v in vals],label=name,color=color,marker=mark,linestyle='--' if m.endswith('_nc') else '-',linewidth=2.5,markersize=7,markerfacecolor='white',markeredgewidth=2)
 for ax in (a,b):ax.grid(axis='y',color='#dfe5e9');ax.set_axisbelow(True);ax.set_ylim(bottom=0);ax.tick_params(labelsize=14)
 fig.suptitle('SPACEV100M',fontsize=27,y=.982);fig.text(.5,.922,'500K × 10 queries  ·  10 threads  ·  W=8  ·  2 SSDs',ha='center')
 fig.legend(*a.get_legend_handles_labels(),loc='upper center',bbox_to_anchor=(.53,.899),ncol=3,frameon=False,fontsize=14)
 fig.subplots_adjust(left=.14,right=.97,bottom=.09,top=.785,hspace=.14)
 a.set_ylabel('QPS');a.yaxis.set_major_formatter(StrMethodFormatter('{x:,.0f}'));a.yaxis.set_major_locator(MaxNLocator(5))
 b.set_ylabel('Reads / query');b.set_xlabel('Recall@10');b.xaxis.set_major_formatter(PercentFormatter(1,decimals=1));b.xaxis.set_major_locator(MaxNLocator(7))
 for ext in ['png','pdf']:
  tmp=root/f'curve.tmp.{ext}';fig.savefig(tmp,dpi=170);tmp.replace(root/f'curve.{ext}')
 plt.close(fig)
def prepare_graphs():
 index={}
 for name in ['native','starling','margo']:
  logical=idxdir/('native_disk.index' if name=='native' else name+'/index_disk.index')
  if name=='native':
   pair=json.loads(native.read_text())
   for x in pair:assert bench.sha(x['path'])==x['sha256']
  else:
   manifest=root/f'{name}-graph.json'
   if manifest.exists():
    pair=json.loads(manifest.read_text())
    for x in pair:assert bench.sha(x['path'])==x['sha256']
   else:
    dest=[root/f'{name}.even.4k',oddroot/f'{name}.odd.4k'];hashes=[hashlib.sha256(),hashlib.sha256()]
    with logical.open('rb') as src,dest[0].with_suffix('.part').open('wb') as even,dest[1].with_suffix('.part').open('wb') as odd:
     while buf:=src.read(8192*4096):
      pages=np.frombuffer(buf,dtype='u1').reshape(-1,4096)
      for i,file in enumerate([even,odd]):
       part=pages[i::2].tobytes();file.write(part);hashes[i].update(part)
     for file in [even,odd]:file.flush();os.fsync(file.fileno())
    pair=[]
    for i,p in enumerate(dest):
     partial=p.with_suffix('.part');expected=hashes[i].hexdigest();assert bench.sha(partial)==expected;partial.replace(p)
     pair.append(dict(path=str(p),pages=p.stat().st_size//4096,sha256=expected,parity=i))
    bench.save(manifest,pair)
  assert sum(x['pages']*4096 for x in pair)==logical.stat().st_size and len({Path(x['path']).stat().st_dev for x in pair})==2
  index[name]=pair
 assert (idxdir/'half/index_disk.index').samefile(idxdir/'native_disk.index')
 return index
def run_point(mode,L,d,graph,threshold):
 pipe=mode.startswith('pipeann');disk=mode.startswith('diskann');nc=mode.endswith('_nc')
 c,e,files,out=bench.setup(mode,L,d)
 logical=Path((c[5] if pipe else bench.flag(c,'--index_path_prefix'))+'_disk.index')
 key='native' if disk or pipe else mode
 pair=graph[key];even,odd=[Path(x['path']) for x in pair]; files.extend([even,odd])
 e.update(MERIT_GRAPH_LOGICAL=str(logical),MERIT_GRAPH_EVEN=str(even),MERIT_GRAPH_ODD=str(odd))
 dodd=oddroot/(d.parent.name+'-'+d.name+'.odd')
 if nc:e['MERIT_D_ODD']=str(dodd)
 if disk:c[3]=str(prior/'build'/('nc-search' if nc else 'lru-search'))
 else:e['LD_PRELOAD']=str(root/'stripe.so')
 cfg=json.loads((d/'command.json').read_text());cfg.update(command=c,environment=e,binary_sha256=bench.sha(c[3]),router_sha256=bench.sha(root/'stripe.so') if not disk else None);bench.save(d/'command.json',cfg)
 env={k:v for k,v in os.environ.items() if not k.startswith(('MERIT_','PIPEANN_','NEIGHBORCACHE_','STARLING_','MARGO_','NC_','OMP_','MKL_','OPENBLAS_','KMP_','LD_PRELOAD'))}|e
 # Load the adapter in the search host only.
 if 'LD_PRELOAD' in env:
  c=c[:3]+['/usr/bin/env','LD_PRELOAD='+env.pop('LD_PRELOAD')]+c[3:]
 meta=dict(mode=mode,L=L,directory=str(d))
 if not (d/'search_done.json').exists():
  state('clearing file caches',**meta);bench.save(d/'cache_clear.json',clear_files(files))
  state('trimming both drives',**meta);log_trim(d/'trim.log')
  with (d/'run.log').open('w') as f:
   before=device_stats();proc=subprocess.Popen(c,env=env,cwd=d,stdout=f,stderr=subprocess.STDOUT);state('search',pid=proc.pid,**meta)
   rc=proc.wait();after=device_stats()
  bench.save(d/'devices.json',dict(before=before,after=after));assert rc==0,(mode,L,rc)
  bench.save(d/'search_done.json',dict(end=bench.stamp()))
 state('scoring',**meta);log=(d/'run.log').read_text()
 assert 'Serving direct graph reads from even/odd stripes' in log
 row=re.findall(rf'^\s*{L}\s+8\s+([\d.]+(?:\s+[\d.]+)+)\s*$',log,re.M);assert len(row)==1,(mode,L,row)
 v=list(map(float,row[0].split()));reads=v[6] if mode=='diskann_nc' else v[3];extra={}
 if not disk:
  counts=list(map(int,re.search(r'routed_graph_pages=(\d+),(\d+)',log).groups()));assert min(counts)>0 and .40<counts[0]/sum(counts)<.60
  extra.update(graph_pages_even=counts[0],graph_pages_odd=counts[1])
 if pipe:
  counts={k:int(n) for k,n in re.findall(r'(\w+)=(\d+)',re.search(rf'PipeANN read counts L={L} ([^\n]+)',log)[1])}
  assert counts['n_hits']>0 and (counts['prefetch_hits']>0)==nc
  reads=(counts['base_pages']+counts['dcache_pages'])/5000000;extra.update(counts)
  assert abs(extra['graph_pages_even']+extra['graph_pages_odd']-counts['base_pages'])<=max(1000,counts['base_pages']*.01)
 if nc:
  writes=list(map(int,re.search(r'D_page_writes_by_disk=(\d+),(\d+)',log).groups()));assert min(writes)>0 and .45<writes[0]/sum(writes)<.55
  pages=int(re.search(r'drained_pages_checked=(\d+)',log)[1]); assert 'seed_owners=3 pages=' in log
  deven=d/('cache_pathseed.data' if pipe else 'result_pathseed.data'); assert deven.stat().st_size==(pages+1)//2*4096 and dodd.stat().st_size==pages//2*4096
  extra.update(d_writes_even=writes[0],d_writes_odd=writes[1],d_pages=pages)
 devices=json.loads((d/'devices.json').read_text());bytes_read=[(devices['after'][dev][2]-devices['before'][dev][2])*512 for dev in stripe_devices()]
 assert min(bytes_read)>10**9 and .38<bytes_read[0]/sum(bytes_read)<.62
 recall=bench.score(out,threshold); sig=bench.sha(out)
 result=dict(mode=mode,L=L,attempt=str(d),qps=v[0],mean_us=v[1],reads_per_query=reads,recall_at_10=recall,result_sha256=sig,read_bytes_even=bytes_read[0],read_bytes_odd=bytes_read[1],**extra)
 latency_key='p999_us' if mode in ('starling','margo') else 'p99_us'
 result[latency_key]=v[2]
 bench.save(d/'result.json',result)
 if nc:deven.unlink();dodd.unlink()
 print(bench.stamp(),mode,L,result['qps'],reads,recall,flush=True);render()
def main():
 if root.parent != Path('/mnt/nvme2'):
  raise SystemExit('Stage the driver in a run directory directly under /mnt/nvme2.')
 state('waiting for active measurement')
 with (root.parent/'ann_performance_measurement.lock').open('a') as lock:
  fcntl.flock(lock,fcntl.LOCK_EX)
  stripe_devices()
  oddroot.mkdir(exist_ok=True)
  state('verifying workload and graph stripes');threshold=bench.truth();graphs=prepare_graphs()
  for m,L in bench.points:
   p=root/'runs'/f'{m}_L{L}';p.mkdir(parents=True,exist_ok=True)
   if list(p.glob('attempt*/result.json')):continue
   attempts=sorted(p.glob('attempt*'));d=attempts[-1] if attempts and (attempts[-1]/'search_done.json').exists() else p/f'attempt{len(attempts)+1}';d.mkdir(exist_ok=True)
   run_point(m,L,d,graphs,threshold)
  r=results(); assert {(v['mode'],v['L']) for v in r}==set(bench.points) and len(r)==36
  receipts=[]
  for v in r:
   f=Path(v['attempt'])/'trim.log';txt=f.read_text();assert txt.count('exit=0')==2 and all(str(m) in txt for m in mounts);receipts.append(dict(mode=v['mode'],L=v['L'],path=str(f),receipt=txt))
  bench.save(root/'trim-audit.json',receipts);render()
  for name in ['starling','margo']:
   for stripe in graphs[name]:Path(stripe['path']).unlink(missing_ok=True)
  state('complete');note(f'六方案双盘 36/36 已完成，每点已核验两个 TRIM 回执、两盘读量及 500 万条结果。[双盘曲线]({root}/curve.png) · [逐点 CSV]({root}/curves.csv) · [全部回执]({root}/trim-audit.json)。')
if __name__=='__main__':
 try:main()
 except Exception as e:
  s=json.loads((root/'status.json').read_text());bench.save(root/'failure.json',dict(state=s,traceback=traceback.format_exc()));state('failed',failed_phase=s,reason=repr(e));note(f'六方案双盘在 {s.get("mode")} L={s.get("L")} 中断。[诊断]({root}/failure.json)。');raise
