# MERIT 实验

运行 MERIT 缓存、trace 或磁盘性能实验前，先查[实验台账](experiments/neighborcache_alignment/EXPERIMENTS.md)和对应的原始记录。条件相同且已有完整结果时直接复用。用户明确要求复测时，保留原结果并单列新一轮。

开始新配置时先登记运行目录和状态。结束后回填指标、配置和原始结果链接。有人询问运行状态时，先核对进程或日志，再更新台账。

每轮磁盘性能实测（含小 trace、基线和每次复测）都由启动脚本在计时前，对本轮参与 I/O 的每个实验 SSD 挂载点执行 `sudo -n /usr/sbin/fstrim --verbose -- <挂载点>`。双盘均分时逐一执行 `/mnt/nvme0` 和 `/mnt/nvme2`。将本轮时间、挂载点、命令输出和退出码保存到运行目录的 `trim.log`；所有盘均成功后才开跑。失败则报告具体盘和原因，修复后重新执行本轮 TRIM。

未特别说明时，DiskANN 指微软官方 [DiskANN C++](https://github.com/microsoft/DiskANN/tree/78256bbab4685e1774e78d331e081a153be26823) 的未修改源码，使用独立构建，记录提交号。默认关闭节点缓存，不加导航图、LRU、NC 或 PipeANN。三盘对比时仅使用与其他方法相同的外部 I/O 条带转发，标明“官方 DiskANN + 三盘转发”。原生单盘直读不加载转发库。项目分支关闭缓存的结果单独标注，不作为官方基线。

SPACEV100M 的 NC 默认使用 main 上的组合优化配置，运行前核对提交、导航图、D-cache 镜像和独立的增量日志路径。
