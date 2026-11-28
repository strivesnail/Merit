import difflib,json,os,shlex,subprocess
from pathlib import Path
out=Path(__file__).resolve().parent
repo=Path('/home/jianz/workload/code/Merit')
single=Path('/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1')
base=repo/'diskann/build'
oldbuild=Path('/mnt/nvme2/spacev100m_lru_nc_t10_20261123/nc_private_code_check/diskann_build')
oldmain=Path('/mnt/nvme2/spacev100m_uniform1m_x10_20261123/L64_shard_clock/dcache20_heat_step_build/search_disk_index.cpp.o')
oldlib=Path(json.loads((single/'runs/diskann_lru_L256/attempt1/command.json').read_text())['command'][3]).parent/'libdiskann_profiled.a'
env=os.environ|{'LIBRARY_PATH':'/home/jianz/miniconda3/lib:/tmp/merit-link-deps/root/usr/lib/x86_64-linux-gnu'}
def cmd(args):
 subprocess.run(args,cwd=out,env=env,check=True)
def flags(b,which):
 return [a for l in (b/which/'flags.make').read_text().splitlines() if l.startswith(('CXX_DEFINES =','CXX_FLAGS =','CXX_INCLUDES =')) for a in shlex.split(l.split('=',1)[1])]
def link(b,app,lib,extras,name):
 c=[a for a in shlex.split((b/'apps/CMakeFiles/search_disk_index.dir/link.txt').read_text()) if not a.startswith('-Wl,--dependency-file=')]
 c[c.index('-o')+1]=name;c[c.index('CMakeFiles/search_disk_index.dir/search_disk_index.cpp.o')]=str(app)
 i=c.index('../src/libdiskann.a');c[i:i+1]=list(map(str,[*extras,lib]));cmd(c)
def header(rev,filename,dst):
 dst.write_bytes(subprocess.check_output(['git','show',rev+':diskann/include/'+filename],cwd=repo))
oldinc=out/'lru-inc';oldinc.mkdir(exist_ok=True)
for name in ['linux_aligned_file_reader.h','aligned_file_reader.h','neighborcache_lock_metrics.h']:
 header('2b31236',name,oldinc/name)
reader=out/'reader.cpp'
cmd(['g++','-I'+str(oldinc),*flags(oldbuild,'src/CMakeFiles/diskann.dir'),'-c',reader,'-o','lru-reader.o'])
link(oldbuild,oldmain,oldlib,[out/'lru-reader.o'],'lru-search')
ncinc=out/'nc-inc';ncinc.mkdir(exist_ok=True)
for name in ['pq_flash_index.h','neighborcache_path_seed.h']:
 header('3433744',name,ncinc/name)
h=ncinc/'neighborcache_path_seed.h';old=h.read_text()
s=old.replace('size_t peak_queued=0;','size_t peak_queued=0;\n    uint64_t full_wait_calls=0, full_wait_ns=0;')
s=s.replace('space.wait(lock,[&]{return queue.size()<queue_capacity;});','auto started=residual::Clock::now();\n            space.wait(lock,[&]{return queue.size()<queue_capacity;});\n            full_wait_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(residual::Clock::now()-started).count();\n            ++full_wait_calls;')
s=s.replace('std::cout<<"peak_queued_pages="','std::cout<<"producer_full_wait_calls="<<full_wait_calls<<" total_wait_ns="<<full_wait_ns<<std::endl;\n        std::cout<<"peak_queued_pages="')
assert s.count('full_wait_calls')==4
h.write_text(s);(out/'timer.patch').write_text(''.join(difflib.unified_diff(old.splitlines(True),s.splitlines(True))))
for folder,target,src,obj in [('src','diskann','pq_flash_index.cpp','nc-pq.o'),('apps','search_disk_index','search_disk_index.cpp','nc-app.o')]:
 cmd(['g++','-I'+str(ncinc),*flags(base,f'{folder}/CMakeFiles/{target}.dir'),'-c',repo/'diskann'/folder/src,'-o',obj])
link(base,out/'nc-app.o',base/'src/libdiskann.a',[out/'nc-pq.o'],'nc-search')
