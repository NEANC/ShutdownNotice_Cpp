> [!WARNING]
> 本项目使用 TRAE IDE 生成与迭代

> [!CAUTION]
> 请注意：由 AI 生成的代码可能有：不可预知的风险和错误！  
> 如您需要直接使用本项目，请**审查并测试后再使用**；  
> 如您要将本项目引用到其他项目，请**重构后再使用**。

# Shutdown Notice (C++)

Windows 系统事件日志监控与通知工具，通过 Server酱 / 钉钉机器人推送关机、重启等关键事件通知。

## 特性

- **零依赖分发**：静态链接 MSVC 运行时，单文件 `.exe` 即可运行
- **多事件支持**：监控 5 种系统事件（ID 41 / 1074 / 6005 / 6006 / 6008）+ 开关机脚本
- **双渠道推送**：支持 Server酱 和钉钉机器人，默认 failover 策略（主通道失败后自动切换备用）
- **一键安装**：PowerShell 脚本自动下载、注册计划任务、生成配置文件
- **钉钉加签**：自动计算 HMAC-SHA256 签名，无需额外配置

## 监控事件

| 程序           | 事件 ID | 说明                                 |
| -------------- | ------- | ------------------------------------ |
| `ID41.exe`     | 41      | 系统未正常关机即重启                 |
| `ID1074.exe`   | 1074    | 用户或程序发起关机                   |
| `ID6005.exe`   | 6005    | 以“系统启动完成”为标题发送开机通知   |
| `ID6006.exe`   | 6006    | 事件日志服务已停止                   |
| `ID6008.exe`   | 6008    | 上一次系统关闭是意外的               |
| `poweroff.exe` | —       | 获取当前计算机名和时间，发送关机通知 |
| `poweron.exe`  | —       | 无参数时单独通知，`--replay` 时补发事件 |

### 实时通知与开机补发

安装程序在任务计划程序的 `Shutdown Notice` 文件夹中启用 **5 个事件任务和 1 个启动告知任务**。关机初期的 1074 由独立任务立即推送，继续使用 `config.ini` 里的 `ack_mode`。它不等待补发任务，也不参加去重或补发。关机过快时仍可能漏掉 1074。

事件日志服务启动时，任务计划程序可能还没有就绪。事件日志服务停止时，任务计划程序也可能已经停止接收事件。为此，“启动告知”在开机 30 秒后执行 `poweron.exe --replay`，按 System 日志的记录号升序补发以下事件。

| 来源 | 事件 ID | 通知内容 |
| --- | --- | --- |
| EventLog | 6006 | 上次关机，显示原始日志时间并标注补发 |
| Microsoft-Windows-Kernel-Power | 41 | 异常重启 |
| EventLog | 6008 | 上次意外关机，与 41 分别发送 |
| EventLog | 6005 | 系统启动完成，保留事件编号。同一条记录只通知一次 |

四个事件任务和启动任务共用程序目录里的 `state.ini`，运行账户需要对该目录有写权限。首次安装以当前 System 日志末尾为基准，不发送之前的记录。升级时保留已有进度和配置，旧配置缺少的键会自动补齐。显式传入的安装参数会更新对应配置，包括恢复为默认值。

- 对这四类事件，即使配置了 `send_completed`，也要收到 HTTP 2xx 和至少一个所选渠道的成功回执才会更新进度。Server酱要求 `code = 0`，钉钉要求 `errcode = 0`。
- 实时任务使用短超时。开机补发时各网络阶段超时为 5 秒，失败后每隔 15 秒重试一轮，最多额外 3 轮。同类记录按顺序确认，某类失败不影响其他类型。程序返回 0 表示成功或无需补发，非零表示处理失败。
- 断电期间无法推送。恢复网络后，可在安装目录手动执行 `.\poweron.exe --replay`。收不到回执或确认后无法保存进度时，下次处理可能重复推送。已被系统日志覆盖或清除的记录无法找回。

## 配置

安装时会自动生成 `config.ini`。手动部署时，将各程序放在同一目录，先运行一次无参数的 `poweron.exe` 生成配置，再填写推送渠道。首次执行 `poweron.exe --replay` 会为缺失的状态文件建立基准。

### 方法一：任务计划程序

1. 打开"任务计划程序"
2. 创建任务 → 触发器 → 新建 → "发生事件时"
3. 日志：`系统`，源：按需选择，事件 ID：对应事件
4. 操作 → 启动程序 → 选择对应的 `.exe`
5. 另建一个“启动时”任务，延迟 30 秒，执行 `poweron.exe`，参数填写 `--replay`。

### 方法二：组策略开关机脚本

1. `gpedit.msc` → 计算机配置 → Windows 设置 → 脚本（启动/关机）
2. 关机 → 添加 `poweroff.exe`
3. 启动 → 添加 `poweron.exe`。无参数会单独发送一次开机通知，已启用补发时可省略这一步，避免收到两条开机消息。

---

## 部署

请在 **管理员 PowerShell** 中运行。

请使用支持 `--replay` 的发行版。安装器会先在独立目录下载并校验程序，再运行一次 `poweron.exe --replay` 建立日志基准。缺少任务所需程序、下载失败或旧版无法建立基准时，安装会在覆盖原程序前停止。升级时仍使用原有 `state.ini`。

### 从本地构建安装或升级

在仓库根目录执行下面的命令。将 `-ExeSource` 指向可信的正式程序目录即可跳过下载。只会复制七个正式程序，目录中的测试程序、配置和进度文件不会被复制。原来使用自定义安装目录的用户需同时指定原来的 `-InstallPath`。

```powershell
.\install-core.ps1 -ExeSource .\build\Release
```

### 一键安装

```powershell
irm https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex
```

### 使用国内源

```powershell
$SN_MIRROR='ghfast.top'; irm https://ghfast.top/https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex
```

### 自定义安装路径

```powershell
$SN_INSTALL_PATH='D:\Tools\Shutdown Notice'; irm https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex
```

### 安装指定版本

```powershell
$SN_TAG = Read-Host '输入支持补发的 Release 标签'
irm https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex
```

### 组合参数

```powershell
$SN_INSTALL_PATH='D:\Tools\SN'; $SN_NOTIFY_MODE='failover'; irm https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex

# 国内源
$SN_MIRROR='ghfast.top'; $SN_INSTALL_PATH='D:\Tools\SN'; irm https://ghfast.top/https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex
```

### 传递参数安装

```powershell
$SN_SENDKEY='SCT123456'; $SN_ACCESS_TOKEN='abc123def'; $SN_SECRET='SEC...'; irm https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex
```

支持传递 `config.ini` 对应参数，无需手动编辑。支持以下配置变量：

| 变量                 | 对应 config.ini 键        | 说明                                      |
| -------------------- | ------------------------- | ----------------------------------------- |
| `$SN_SENDKEY`        | `[serverchan] sendkey`    | Server酱 SendKey                          |
| `$SN_ACCESS_TOKEN`   | `[dingtalk] access_token` | 钉钉机器人 token                          |
| `$SN_SECRET`         | `[dingtalk] secret`       | 钉钉加签密钥                              |
| `$SN_NOTIFY_MODE`    | `[notify] mode`           | primary_only / failover / both_sequential |
| `$SN_NOTIFY_PRIMARY` | `[notify] primary`        | dingtalk / serverchan                     |
| `$SN_ACK_MODE`       | `[http] ack_mode`         | response_header / send_completed          |

### 卸载

```powershell
$SN_UNINSTALL=$true; $SN_REMOVE_FILES=$true; irm https://raw.githubusercontent.com/NEANC/ShutdownNotice_Cpp/master/install.ps1 | iex
```

---

## 构建

### 依赖

- CMake ≥ 3.15
- Visual Studio 2019+ 或 Build Tools for Visual Studio
- Windows 10/11 SDK（包含 C++/WinRT、wevtapi.lib、winhttp.lib 和 windowsapp.lib）

### 编译

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
powershell.exe -NoProfile -File .\tests\test-install.ps1
pwsh.exe -NoProfile -File .\tests\test-install.ps1
```

CTest 的测试程序单独输出到 `build/tests`。本地回归测试使用隔离配置、模拟推送和只读系统日志，不会向真实渠道发送通知或注册系统任务。

---

## License

[WTFPL](./LICENSE)
