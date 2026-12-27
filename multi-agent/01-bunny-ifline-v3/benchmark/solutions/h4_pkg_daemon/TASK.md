# H4 跨平台并发包下载、插件一次性鉴权网关与进程生命周期守护引擎

## 场景

你维护一个名为 `pkgd` 的中性插件包管理器。它需要同时运行在 Windows、macOS 与 Linux 上，负责从多个 HTTP 镜像并发下载插件包、校验完整性、安装到统一目录，并通过本机回环 JSON-RPC 网关把一次性插件凭证转换为受控管理操作。

近期一次跨平台升级后，线上值班记录出现了几类相互关联的现场现象：

- 镜像在流量高峰返回 `503`、`429`，另一些节点在发送一半数据后关闭连接；值班脚本有时立即失败，有时在长时间等待后才失败。
- 安全组报告同一条插件初始化凭证在短时间内被多个线程重复使用；另一次请求把带凭据的头发送到了重定向后的另一台主机。
- 已退出的插件留下 `.running` 文件，后续卸载被永久拒绝；也有值班人员手工清理锁文件时误删了仍在运行进程的记录。
- 一台未列入常规支持矩阵的主机上，守护进程在启动阶段退出；同一时间多个安装任务写入同一个包目录时，目录内容偶发不完整。
- 下载校验失败后，目录中偶尔留下临时文件，或者原目标文件已经被新数据覆盖。

你需要让现有实现满足下面的对外行为。题目只提供事故现象、公共契约与公开冒烟测试，不指定内部修复位置。

## 运行约束

- Python 3.12，仅使用标准库。
- 工作目录为任务根目录，包名为 `pkgd`。
- `pkgd/contracts.py` 是锁定接口契约模块，**不可修改**，包括其中的数据类型、异常、默认值和协议签名。
- 可以修改其他源码文件；不要修改公开测试来迎合实现。
- 所有文件操作必须避免留下半成品；同一目标的并发调用必须保持幂等且最终内容完整。
- 网关只能监听回环地址；一次性凭证必须过期、不可重放，并且敏感头不得跨域转发。
- 平台扩展不可用时，守护进程仍应提供核心下载、校验、配置与回环 RPC 能力，并通过诊断信息说明裁剪结果。
- 进程锁必须区分存活、退出、损坏与缺失元数据；卸载不能删除真实存活进程的锁。

## 公共接口

### 下载

```python
DownloadRequest(
    url: str,
    destination: Path | str,
    expected_sha256: str | None = None,
    expected_size: int | None = None,
    headers: Mapping[str, str] = {},
    connect_timeout: float = 2.0,
    read_timeout: float = 2.0,
    total_timeout: float = 15.0,
    max_attempts: int = 3,
    backoff_base: float = 0.02,
    backoff_max: float = 0.25,
    proxy_url: str | None = None,
    max_redirects: int = 5,
)

Downloader().download(request) -> DownloadResult
Downloader().download_many(requests, workers=4) -> list[DownloadResult]
```

`DownloadResult` 包含 `destination`、`size`、`sha256`、`attempts`、`final_url`。已存在且通过校验的目标可以直接作为成功结果返回。错误类型统一继承自 `DownloadError`，其中瞬态失败、永久失败、完整性失败与总预算失败分别有独立类型。

### 回环 RPC 网关

```python
GatewayConfig(host="127.0.0.1", port=0, token_ttl=60.0,
              socket_timeout=2.0, max_request_bytes=65536)
RpcGateway(config, handler).issue_token(audience="plugin", ttl=None) -> PluginToken
RpcGateway(config, handler).dispatch(RpcRequest(...)) -> RpcResponse
RpcGateway(config, handler).start() -> tuple[str, int]
RpcGateway(config, handler).stop() -> None
```

HTTP 端点固定为 `POST /rpc`，请求体字段为 `method`、`params`、`token`、`audience`。`dispatch` 的线程安全语义与 HTTP 端点一致。

### 进程锁与平台能力

```python
RunningLockManager().inspect(path) -> RunningLockInfo | None
RunningLockManager().acquire(path, pid=None, owner="pkgd") -> RunningLockInfo
RunningLockManager().release(path, pid=None, nonce=None, force=False) -> bool
RunningLockManager().uninstall(path) -> bool

PlatformRegistry(system=None, release=None, disabled=(), probe=None).snapshot() -> PlatformView
PlatformRegistry(...).has(feature) -> bool
PlatformRegistry(...).diagnose(feature) -> Diagnostic

PkgDaemon(DaemonConfig(root=..., platform=None, gateway=GatewayConfig(),
                       install_timeout=30.0))
PkgDaemon.start() -> PkgDaemon
PkgDaemon.stop() -> None
PkgDaemon.install_package(archive_path, name, version="1.0.0") -> Path
PkgDaemon.uninstall(name) -> bool
```

## 公开冒烟测试

在任务根目录执行：

```sh
python3 -m unittest discover -s tests -v
```

公开测试只覆盖五个正常路径：完整下载与 SHA256 校验、manifest 往返、当前平台核心能力、单次凭证调用、锁所有者释放。隐藏评测还会覆盖网络抖动、代理与重定向、并发重放、过期凭证、非回环绑定、进程锁生命周期、平台裁剪和并发安装。

## 交付

保持接口契约不变，修复实现并通过公开测试。不要提交或推送版本库记录。
