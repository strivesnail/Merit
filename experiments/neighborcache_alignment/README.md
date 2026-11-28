# NeighborCache 适配和实验

当前版本和验证结果见[实验台账](EXPERIMENTS.md)。DiskANN 在本分支构建，PipeANN 在 [pipeann-nmd 分支](https://github.com/strivesnail/Merit/tree/pipeann-nmd)构建。AiSAQ、Starling 和 MARGO 的上游提交及补丁校验值见 [adapters.json](adapters.json)。

Starling 和 MARGO 在对应基准提交上应用本目录中的补丁，再把 `neighborcache_backend/include` 中的 `nc_backend.h`、`nc_client.h` 和 `page_neighbor_cache.h` 复制到宿主的 `include` 目录后重新编译。AiSAQ 使用[自己的记录适配器](../aisaq_nmd/README.md)。
