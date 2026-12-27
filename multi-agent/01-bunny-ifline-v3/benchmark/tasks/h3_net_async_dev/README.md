# H3 工作区

本目录包含一个 C11 异步设备协议栈骨架。`include/xnet_abi.h` 定义公开数据布局与函数，`include/xnet_hooks.h` 定义实时临界区与慢速输出监测接口，二者为锁定文件。

## 模块

- `src/xnet_device.c`：五阶段设备生命周期、全局发布和状态查询。
- `src/xnet_pool.c`：固定块零拷贝包池与引用计数。
- `src/xnet_frag.c`：有界分片重组、覆盖跟踪和超时回收。
- `src/xnet_timer.c`：四层时间轮、回调重入和跨线程取消。
- `src/xnet_conns.c`：动态连接目录与点时间快照导出。
- `src/xnet_hooks.c`：线程局部临界区状态和原子监测计数。
- `src/xnet_wire.c`、`src/proto_hdr.c`：帧解码、校验和重组入口。
- `src/crc32.c`、`src/addr_fmt.c`、`src/hex_dump.c`、`src/metrics_ring.c`、`src/xnet_metrics_summary.c`、`src/xnet_diag.c`：诊断与格式化辅助模块。

## 入口

```sh
make test
```

运行 `tests/smoke_test.c`。接口语义、实时约束与异常生命周期要求以 `TASK.md` 为准。
