# Dice!Next 开发团队反馈服务

玩家发给骰主的 M 编号反馈保存在本机核心，无需部署本服务。发给开发团队的 D 编号反馈由独立服务接收。骰主转交时生成新的 D 编号，只提交确认过的内容。原始玩家标识及 M 编号的对应关系保留在核心。本服务不会自动向 GitHub 创建公开 Issue。

## 本机验证

在 Dice-Next 仓库根目录执行以下命令。服务只依赖 Python 3.9+ 标准库，临时密钥在重启后会变化。正式部署时请从密钥管理系统注入固定密钥。

```sh
cd tools/feedback
python3 -B -m unittest -v
export FEEDBACK_ADMIN_KEY="$(python3 -c 'import secrets; print(secrets.token_urlsafe(48))')"
export FEEDBACK_RELEASE_KEY="$(python3 -c 'import secrets; print(secrets.token_urlsafe(48))')"
python3 -B server.py
```

默认监听 `127.0.0.1:8096`。在本机浏览器打开 [管理后台](http://127.0.0.1:8096/)，用上述管理密钥进入。可按状态、类别、核心版本、适配器和关键字筛选，查看统计、下载用户选中的附件、回复、标记重复反馈、关联 DiceZone 仓库的 Issue 及指定修复版本。

本地核心启动前可设置 `DICE_FEEDBACK_URL=http://127.0.0.1:8096`，WebUI 通过核心提交。Flutter 测试构建传入 `--dart-define=DICE_FEEDBACK_URL=http://127.0.0.1:8096`。真机的回环地址指向手机自身，异机联调请使用受控 HTTPS 域名。切换服务地址后旧凭证不会发送到新地址。

## 上线配置

默认客户端地址为 `https://feedback.dice.zone`。先配置域名、证书和反向代理，再开放官方通道。服务进程仅在内网或回环接口运行，公开访问由代理承接。

| 变量 | 用途 |
| --- | --- |
| `FEEDBACK_ADMIN_KEY` | 必填。至少 32 个字符的独立随机管理密钥，仅供受信任的开发团队使用 |
| `FEEDBACK_RELEASE_KEY` | 可选。至少 32 个字符，必须与管理密钥不同。仅用于发布事件 |
| `FEEDBACK_HOST`、`PORT` | 直接运行时默认 `127.0.0.1` 和 `8096` |
| `FEEDBACK_DB` | 默认为工作目录下的 `feedback.db`。容器默认使用 `/data/feedback.db` |
| `FEEDBACK_TRUST_PROXY` | 默认关闭。仅在端口无法被客户端直连且代理覆盖 `X-Real-IP` 为真实来源地址时设为 `1` |

使用 Docker 时先将正式密钥注入当前环境，在本目录执行以下命令。

```sh
docker build -t dice-next-feedback .
docker run -d --name dice-next-feedback --restart unless-stopped \
  -p 127.0.0.1:8096:8096 -v dice-feedback:/data \
  -e FEEDBACK_ADMIN_KEY -e FEEDBACK_RELEASE_KEY dice-next-feedback
```

- 容器以 UID 65534 运行。使用宿主目录挂载时，确保该账号可在目录中创建 SQLite 数据、WAL 和共享内存文件。使用 SQLite 在线备份或停服后完整备份，恢复时验证附件、消息和查询凭证。
- 代理需透传 `Authorization` 和 JSON 请求体。为管理页面 `/` 与 `/v1/admin` 设置受限访问，客户端仅需访问 `/v1/tickets` 及其子路径。给请求体、连接数、速率和超时设限。不要记录授权头、反馈正文、联系方式或附件。
- 每个来源每 10 分钟最多新建 30 条反馈。共享代理地址会共用限额。请求体不超过 5 MiB，最多 5 个附件，解码后总计 3 MiB，仅允许 PNG、JPEG、UTF-8 文本或 JSON。正文最多 6000 个 UTF-8 字节。下载的附件按外部文件处理。
- 服务保存消息、可选环境、联系方式和附件。制定数据保留、备份及删除流程。客户端删除本地记录不会清除已提交到服务端的副本。截图和手动输入的内容仍需提交者检查。

## 接口与凭证

所有写入或查询使用 JSON POST，凭证放入 `Authorization: Bearer <密钥>`，不放入 URL。服务器仅存储每条工单查询凭证的摘要。客户端应在首次请求前保存独立的随机凭证，编号不可充当凭证。

| 路径 | 行为 |
| --- | --- |
| `/v1/tickets` | 提交 `id`、`title`、`text` 等字段。编号为 D 加 12 位大写十六进制字符，凭证为 32 个随机字节的十六进制编码。同编号同凭证可安全重试 |
| `/v1/tickets/<编号>` | `action` 为 `get`、`reply` 或 `close`。后两项需要唯一的 `nonce`，网络重试复用原值 |
| `/v1/admin` | 管理密钥可执行 `list`、`detail`、`edit` |
| `/v1/release` | 发布密钥可提交正式版本，例如 `{"version":"3.1.2"}` |

核心的 `/api/feedback` 仅供具有完整权限的面板调用。核心在主数据库旁的 `.feedback.db` 后缀文件中保存本地工单与访问凭证，需一并保护。核心会重试待发项，正常情况下约每 5 分钟同步一次，已关闭的工单每天同步，收到发布事件后停止轮询。平台无法主动私聊时，玩家可在私聊中用 `.fb list`、`.fb 编号` 查看。APP 直提交的访问凭证仅保存在本设备应用支持目录下的 `feedback` 文件夹中，请勿将这些文件随错误报告上传。

## 发版联动

在 Dice-Next 仓库配置同名 Actions Secret `FEEDBACK_RELEASE_KEY`，只填写发布密钥。正式版发布后，`.github/workflows/release.yml` 会通知默认域名，未配置密钥时跳过。通知失败不阻断发版。自建域名需要同步调整工作流的目标地址。

管理后台填写形如 `3.1.2` 的修复版本。精确匹配发布版本的反馈及其关联的重复反馈会收到修复消息并关闭，已忽略的反馈跳过。重复发布同一版本不会再次追加通知。需要补发时可在受信任环境中重放实际发布版本。

```sh
curl --fail --silent --show-error --max-time 15 \
  -H "Authorization: Bearer $FEEDBACK_RELEASE_KEY" \
  -H 'Content-Type: application/json' \
  --data '{"version":"3.1.2"}' https://feedback.dice.zone/v1/release
```

上线前在隔离环境依次验证建单、越权查询拒绝、管理回复、转交、版本发布、再次发布返回 `changed = 0`。再使用实际适配器检查私聊送达和不支持私聊时的查询路径。
