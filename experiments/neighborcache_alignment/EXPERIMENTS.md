# MERIT 缓存与 I/O 实验台账

这份台账收录了本机上已核实的 SpaceV100M 缓存实验。按实验问题查下面的表，再打开原始结果。全量 `500k×10` 共 500 万次查询，冷前缀只取其中前 50 万次。`10k×10` 是另一份共 10 万次查询的 trace。三者分别比较。

开跑前核对 trace 指纹和截取范围、代码或二进制版本、缓存参数、查询和写线程数、文件落盘位置、清缓存与 TRIM 条件。已有逐查询日志能回答的问题，直接重算指标。新实验先记运行中，完成后补数据。取消或失败的运行保留状态。

从 2026-11-26 起，每次新测量都按[仓库实验规则](../../AGENTS.md)在计时前自动 TRIM 所有参与 I/O 的实验 SSD。每次重复测量单独执行，将运行目录的 `trim.log` 随结果登记。

## 最多三个相邻新 seed 共用一页

已完成 500k×10，复用双 seed 自动 TRIM 组 coseed-bothtrim1。新组按相同 seed 顺序尝试最多三个，去重后超过 10 个节点或第三个 seed 已有页时回退到两个；前两个不能共页时从第一个单独组页。4 KiB 页、双盘均分、10 个查询线程、4 个写线程。运行命令为 `python3 triseed_run.py triseed-bothtrim1`。39930 单查询验证前两盘各 TRIM 11.2 GiB，全量前再次执行，两盘均返回 0 B、退出码 0。[实现差异](/mnt/nvme2/merit-io-diagnosis-full/triseed-build/triseed.patch) · [配置与指纹](/mnt/nvme2/merit-io-diagnosis-full/triseed-bothtrim1/command.json) · [全量 TRIM 回执](/mnt/nvme2/merit-io-diagnosis-full/triseed-bothtrim1/trim.log)

相对于双 seed，本轮 QPS 从 12,744.07 到 13,281.24（+4.22%），平均/P99 延迟从 753.92/1,803 到 722.48/1,788 µs。prefetch 命中占全部节点访问的比例从 31.2619% 到 32.3236%，N 命中从 34.1316% 到 34.2672%。每查询读 D 页从 17.7488 到 16.2167，读原图从 4.3162 到 4.3134。后台写页次数从 8,436,037 到 7,414,370，补页时读旧页次数从 1,217,837 到 1,274,099。最终 4,936,086 页，其中 1,967,564 张有三个 seed，填入 16,185,518 个节点槽。500 万组 Top-10 ID、距离校验一致，写队列已排空。39930 冷访问，27 个 seed 从 14 页降至 10 页（7 页三个，3 页两个），逐槽核对全覆盖原 61 个节点；第 10 次访问 N 命中均为 19，prefetch 从 35/82 到 39/82，读 D 页从 20 到 15。[全量对照](/mnt/nvme2/merit-io-diagnosis-full/triseed-bothtrim1/comparison.csv) · [39930 页内容](/mnt/nvme2/merit-io-diagnosis-full/triseed-39930/coverage.json) · [逐次访问](/mnt/nvme2/merit-io-diagnosis-full/triseed-bothtrim1/39930.csv)

2026-11-26，DiskANN 和 PipeANN+NC 三 seed 功能验证已完成，各次磁盘实测预先对参与的 SSD 自动 TRIM。DiskANN 查询 39930 的 Top-10 ID、距离、两份物理 D 页文件与三 seed 实验版逐字节一致。PipeANN 使用 SPACEV 128 条不同查询重复 3 次（384 次），L=32、2 查询线程，带缓存时开启原索引逐记录核验。beam=8 的新模式共写出 1,103 张三 seed 页，实际读取 2,884 张 D 页，5,362 次 prefetch 命中。一次样本中不启用 NC、旧 NC、新 NC 的 Recall@10 分别为 90.68%、89.22%、89.56%，旧 NC 与新 NC 有 341/384 条 Top-10 列表完全一致。[验证结果](/mnt/nvme2/merit-pathseed-port-validation/recall.json) · [原始日志](/mnt/nvme2/merit-pathseed-port-validation/beam8on/run.log)

## 全仓 NC 清理验证

DiskANN 查询 39930 的 Top-10 ID、距离及两个 D 文件与三 seed 实验版逐字节一致。PipeANN 使用 128 条不同查询重复 3 次，L=32、beam=8、两查询线程，逐条读取原图核对缓存返回的数据。最终构建的 Recall@10 为 89.48%，与清理前三 seed 的上一轮相比有 349/384 条 Top-10 列表完全一致。每轮先对 nvme0 和 nvme2 自动 TRIM，两盘回执均为 exit=0。原始记录在 `/mnt/nvme2/merit-pathseed-cleanup-validation`，最终构建的[核验结果](/mnt/nvme2/merit-pathseed-cleanup-validation/release/result.json)和[读回日志](/mnt/nvme2/merit-pathseed-cleanup-validation/release/beam8on/run.log)单独保存。

## PipeANN 当前三 seed，10k×10 开关对照

运行目录 `/mnt/nvme2/merit-pipeann-triseed-10kx10-342esbsh`。已完成，使用相同 PipeANN 二进制、10 查询线程、L=32、beam=8、15306 个 N 节点与 3200 张 prefetch 页，关闭逐记录核验。原图在 nvme2，开启 NC 时 D 页按奇偶号均分到 nvme2 和 nvme0。

每组一轮，PipeANN 关闭 / 开启三 seed NC 的 QPS 为 7,009.46 / 12,755.49（+81.98%），前台原图加 D 读页为 73.1628 / 33.2839 页/查询（−54.51%），Recall@10 为 90.81% / 89.84%。开启后 N / prefetch 命中占全部查找 7.90% / 32.56%，排空后每物理页 5.70 个节点。两组实际查找次数分别为 7,316,278 和 6,306,749。参与盘每轮 TRIM 均成功。[基线](/mnt/nvme2/merit-pipeann-triseed-10kx10-342esbsh/off/result.json) · [三 seed](/mnt/nvme2/merit-pipeann-triseed-10kx10-342esbsh/on/result.json) · [最终页统计](/mnt/nvme2/merit-pipeann-triseed-10kx10-342esbsh/on/run.log)

## SPACEV100M 六种方案全量实测曲线

运行目录 `/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1`，本轮全部从头跑，共 36 个新点。DiskANN+LRU、DiskANN+NC、PipeANN+LRU、PipeANN+NC 分别跑 L=16/32/64/128/256/512，Starling、MARGO 分别跑 L=10/16/32/64/128/256，单盘 nvme2、500k×10、10 查询线程、W=8、4 写线程，每轮自动 TRIM。记录见[状态](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/status.json)及[逐点 CSV](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/curves.csv)。

所有 36 个点强制在搜索前冷启动并单独 TRIM，搜索重试重新 TRIM。当前 NC 提交 `3433744`，保留每轮程序和后端 SHA-256。第一轮 PipeANN+NC L=32 已启动，[首轮回执](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/runs/pipeann_nc_L32/attempt1/trim.log)。

PipeANN+NC L=32 全部 500 万次查询及 Recall 核验完成。第二点开跑前已修复评分进程持有 trace 映射的问题，改为只在计分期间映射；后续每个搜索仍独立清缓存和 TRIM。

2026-11-27 04:17 UTC，已完成 21/36 点，六种方案的 L=16、32、64 均已完成。第 22 点 DiskANN+LRU L=128 正在搜索。已启动的 22 个实测点均有 nvme2 TRIM 成功回执，本点 TRIM 51.5 GiB。见[阶段曲线](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/curve.png)及[本轮回执](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/runs/diskann_lru_L128/attempt1/trim.log)。

2026-11-27 04:34 UTC，已完成 22/36 点。DiskANN+LRU L=128 实测 2,994.37 QPS、142.25 页/查询、Recall@10 95.37752%。Starling L=128 正在搜索，已启动的 23 点均有 nvme2 TRIM 成功回执。[逐点结果](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/curves.csv) · [当前轮回执](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/runs/starling_L128/attempt1/trim.log)

2026-11-27 15:31 UTC，30/36 点完成，各方案 L=16 至 256 已齐。PipeANN+NC L=512 首次运行时 nvme2 可用空间降为零，临时 D 文件占 115 GiB，本轮无有效结果。保留日志并释放失败轮临时页文件。先运行 Starling/MARGO L=10、PipeANN/DiskANN+LRU L=512，仍逐点自动 TRIM。[中断记录](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/runs/pipeann_nc_L512/attempt1/interruption.json) · [本轮实测](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/curves.csv)。

2026-11-27 15:35 UTC，Starling L=10 首次准备阶段暂停调度，给单盘 L=512 腾空间。计划把 10 月 fullvector、two_page_expand 两组 prefill 的九个 dc.pages 逐个复制校验后迁至 nvme3，原路径保留符号链接。归档结束后星形方案重新清缓存并 TRIM，再开计时。归档清单在 /mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/archive-pages.jsonl。

2026-11-27 15:40 UTC，已逐字节校验归档 9 个历史 prefill 页文件至 nvme3，原路径用符号链接访问，nvme2 实际释放 110.30 GiB，可用 225.27 GiB。单盘测试调度已恢复，Starling L=10 attempt2 正在重新 TRIM。DiskANN L=256 两个方案的平均读 I/O 计时为 5,128.26 / 4,319.02 µs，读 I/O 之外为 903.10 / 1,563.60 µs（LRU / NC）。[归档清单](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/archive-pages.jsonl) · [LRU 日志](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/runs/diskann_lru_L256/attempt1/run.log) · [NC 日志](/mnt/nvme2/spacev100m-six-measured-3433744-9fls9md1/runs/diskann_nc_L256/attempt1/run.log)。

## DiskANN L=256 双盘均分复测

准备中。运行目录 /mnt/nvme2/merit-diskann-dual-L256-8481c0mk，单盘六方案的 DiskANN+NC / DiskANN+LRU L=256 为基线。500k×10、10 查询线程、W=8、NC 4 写线程；两种配置原图各 4 KiB 奇偶页均分，NC 的 D 页也均分，每点重新对 nvme0、nvme2 执行 TRIM。清理后已核对 nvme2 可用 225 GiB，nvme0 约 360 GiB。NC 另计满队列等待。[双盘运行目录](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk)。

双盘 L=256 diskann_nc 已完成，2,186.94 QPS，117.64 页/查询，Recall@10 97.24418%。[结果](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk/diskann_nc/result.json) · [两盘 TRIM](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk/diskann_nc/attempt1/trim.log)。

双盘 L=256 diskann_lru 已完成，1,976.13 QPS，266.20 页/查询，Recall@10 97.24418%。[结果](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk/diskann_lru/result.json) · [两盘 TRIM](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk/diskann_lru/attempt1/trim.log)。

双盘两组完成，NC 相对 LRU 的 QPS 增益 +10.67%，单盘对应增益 +2.42%。[双盘汇总](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk/comparison.json)。

双盘 NC 的前台满队列等待共 363 次、1.28451 秒，摊到 500 万次查询为 0.25690 µs/查询。后台写 nvme2 / nvme0 各 19,180,102 / 19,182,079 页次。单盘到双盘的 NC 平均读 I/O 由 4,319.02 降至 2,989.67 µs，总延迟由 5,882.62 降至 4,479.00 µs；单盘未单计满队列等待。双盘 NC / LRU 的 P99 分别为 11,051 / 5,953 µs，Top-10 ID 文件 SHA-256 与各自单盘一致。[NC 原始日志](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk/diskann_nc/attempt1/run.log) · [LRU 原始日志](/mnt/nvme2/merit-diskann-dual-L256-8481c0mk/diskann_lru/attempt1/run.log)。

## SPACEV100M 六方案双盘实测曲线

已登记，目录 /mnt/nvme2/spacev100m-six-dual-3433744-a24jl019，另一盘目录 /mnt/nvme0/spacev100m-six-dual-3433744-a24jl019。整套 36 点重新实测，既有双盘 DiskANN L=256 对照单列。沿用单盘的 trace、内存配额、10 查询线程、W=8。每个点含重试先清文件缓存，再对 nvme0、nvme2 各执行一次 TRIM 并保存回执。原图及 NC 的 D 页按 4 KiB 页号奇偶均分。[运行状态](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/status.json) · [配置](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/protocol.json)。

双盘六方案 L=32 首轮完成，已验证各方案的两盘 TRIM、设备读量和输出。按 DiskANN+LRU、DiskANN+NC、PipeANN+LRU、PipeANN+NC、Starling、MARGO 排列，QPS 分别为 9,059.44、13,027.40、13,211.76、16,249.39、8,843.21、7,722.60。其余点继续调度。[六方案实时曲线](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/curve.png) · [实测明细](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/measured.csv)。

2026-11-27 20:26 UTC，已完成 9/36 点，DiskANN+LRU L=16 正在搜索。已启动的 10 轮均有两盘成功的 TRIM 回执，本轮 nvme0 / nvme2 分别为 6.9 / 7.1 GiB。[本轮回执](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/runs/diskann_lru_L16/attempt1/trim.log)。

2026-11-27 23:02 UTC，已完成 21/36 点。六个方案的 L=16、32、64 均已完成，第 22 点 DiskANN+LRU L=128 正在搜索。已启动的 22 轮两盘 TRIM 均成功，本轮两盘各 25.8 GiB。[本轮回执](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/runs/diskann_lru_L128/attempt1/trim.log) · [逐点数据](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/measured.csv)。

2026-11-28 00:58 UTC，双盘已完成 25/36 点，六个方案 L=16、32、64、128 已齐。PipeANN+NC L=256 为 3,414.82 QPS、155.95 页/查询、Recall@10 97.119%。当前正在运行双盘 PipeANN+LRU L=256，已启动的 26 轮两盘 TRIM 均成功。[实时曲线](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/curve.png) · [实测数据](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/measured.csv)。

2026-11-28 重启后按 UUID 只读核验。双盘六方案有 29/36 个完成点，500 万行 Top-10 ID 文件的 SHA-256 均与留存曲线 CSV 的摘要相符，29 点的两盘 TRIM 回执均在。MARGO L=256 的目录只有命令记录，在当前只读视图中无完成结果；另 6 点未启动。双盘的 status.json、measured.csv 和 Starling L=256 的 result.json 在本次挂载视图中全零，已将可恢复的逐点 CSV 和该点元数据另存系统盘。[恢复明细](/home/jianz/.local/state/merit/recovery-20261128/measured.csv) · [核验清单](/home/jianz/.local/state/merit/recovery-20261128/verified.json)。单盘六方案已评分的 32 点、另一次双盘 L=256 的 2 点亦通过 ID 文件校验。已确认 /etc/fstab 及 systemd 开机单元按 UUID 挂载 /mnt/nvme0 与 /mnt/nvme2。恢复计量时按挂载点解析块设备，重启后的 nvme0 标签位于 nvme1n1。

2026-11-28 18:29 UTC，双盘恢复读写。日志回放后原始 29 份结果可解析且摘要与 measured.csv 一致。登记从 MARGO L=256 attempt2 续跑剩余 7 点，逐点双盘 TRIM。采集块设备统计时按挂载点和 UUID 识别。[运行目录](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019)。

2026-11-28 18:34 UTC，原双盘测试已恢复后台调度。进度 29/36，MARGO L=256 attempt2，阶段 trimming both drives。本次重建的 PipeANN+NC 主程序 SHA-256 与重启前一致。每点继续要求两盘回执均成功。[当前状态](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/status.json) · [本轮 TRIM](/mnt/nvme2/spacev100m-six-dual-3433744-a24jl019/runs/margo_L256/attempt2/trim.log)。

## DiskANN 搜索优化合并验证

2026-12-01，已完成。与发布前的 main（9535a6b）逐字节比较 Top-10 ID 和距离。索引及 D 页位于 tmpfs，每组 1,600 条查询、4 个查询线程、4 个写线程、W=8。L=32、L=512、L=32 打开 PQ 预过滤三组均一致。L=512 将原图按 4 KiB 奇偶条带拆到两个文件后也全部一致，该组排空并核验了 10,090 张 D 页。后端四项 CTest 全部通过。[常规验证](/home/jianz/workload/merit-bench/publish-diskann-oQ2hLJcz/new-smoke.json) · [条带验证](/home/jianz/workload/merit-bench/publish-diskann-oQ2hLJcz/striped-smoke.json) · [CTest](/home/jianz/workload/merit-bench/publish-diskann-oQ2hLJcz/ctest.log)

此前在 SPACEV100M 冷启动首 50 万查询上分别测量了读盘与计算重叠、复用每轮数组、缓存父 seed 指针的局部开销。各组以补页批读为基线。参数为 L=512、W=8、10 个查询线程和 4 个写线程。此次四项合并的验证只校验查询及落盘结果。[逐项实验记录](/home/jianz/workload/merit-bench/l512-search-ablation-D9nyOYuJ/results.md)

2026-12-03. SPACEV100M, L=32, 500K × 10, SSD 0+1. The eviction-triggered cache with windowed statistics, slot-based N-cache LRU and prefetch entry reuse achieved 14,839.59 QPS and 5.606 GiB peak RSS. All five variant runs reproduced the baseline top-10 IDs and distances. [Build and measurements](eviction_seed_packing/README.md).

## DiskANN M-cache and paired heaps

2026-12-03. Registered L=32 correctness run. Two passes over the first 3,000 SPACEV100M queries, 10 search workers, 4 writers, D cap 128 pages, M cap 16,384 records, prefetch 64 pages, N-cache 256 nodes, SSD 0+1. The runner trims both mounts before search. [Run and raw receipts](/home/jianz/workload/merit-bench/diskann-mcache-heap-IuuC6VmP/pressure).

The initial integration reproduced all 6,000 top-10 ID and distance rows, with 120 replacements and 128 verified slots. Registered a second run with historical N-residency admission and non-promoting N-cache reads during assembly, same pressure configuration and fresh dual TRIM. [Final run](/home/jianz/workload/merit-bench/diskann-mcache-heap-IuuC6VmP/pressure-final).

Completed. Final policy: 128 admissions, 14 replacements, 475 refreshes and 617 page writes. Search read 9,229 D pages and assembly issued 9,392 additional base reads. All 6,000 top-10 ID and distance rows exactly matched the reference, and all 128 resident pages passed disk readback. Each D stripe occupied 262,144 bytes. [Audit](/home/jianz/workload/merit-bench/diskann-mcache-heap-IuuC6VmP/pressure-final/audit.json) · [TRIM](/home/jianz/workload/merit-bench/diskann-mcache-heap-IuuC6VmP/pressure-final/trim.log) · [Search log](/home/jianz/workload/merit-bench/diskann-mcache-heap-IuuC6VmP/pressure-final/query.log).
