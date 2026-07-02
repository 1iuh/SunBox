# web/ —— 预压缩前端资源

本目录存放 **已经 gzip 压缩好**的静态资源。固件不会在这里做压缩,直接把字节编进
flash(PROGMEM),请求时按 `Content-Encoding: gzip` 原样发出。

## 放什么

脚本**递归扫描** `web/` 下所有 `*.gz`,自动映射为请求路径(`web/` 为根,去掉 `.gz`)。
因此支持 Vite 等构建工具的带 hash 产物,无需改固件代码:

| 文件 | 请求路径 | MIME |
| --- | --- | --- |
| `web/index.html.gz` | `GET /` | text/html |
| `web/assets/index-<hash>.css.gz` | `GET /assets/index-<hash>.css` | text/css |
| `web/assets/index-<hash>.js.gz` | `GET /assets/index-<hash>.js` | application/javascript |
| 其他 `*.gz` | 按相对路径(去 .gz) | 按扩展名推断 |

> `index.html` 里 `<link>`/`<script>` 的引用路径要和文件实际相对路径一致
> (Vite 默认就是 `/assets/xxx`),固件会原样匹配。

## 怎么生成 gz(压缩请自行完成,脚本不管这一步)

在仓库根目录,把构建产物压缩为 `.gz`(任选工具):

```powershell
# 例:gzip(Git for Windows / WSL 自带)
gzip -9 web/index.html
gzip -9 web/assets/index-C2VtJ0GX.css
gzip -9 web/assets/index-P9HrwScv.js
```

## 生成头文件并编入固件

```powershell
powershell tools/gen_web_assets.ps1
```

会在仓库根生成 `web_assets.gz.h`,打印每个资源的字节数与合计大小。之后重新
编译上传 `SunBox.ino`:

- 头文件存在 → `WEB_UI_ENABLED=1`,`/` 返回 HTML 页面,`/assets/*` 按路径分发对应资源。
- 头文件不存在 → `WEB_UI_ENABLED=0`,`/` 回退为旧的 JSON 说明,固件照常编译运行。

## 远程热更新(可选)

除了把资源编进固件,设备还支持**运行时从 HTTP 拉取新 UI**(不改固件、无需文件系统)。
流程见 `API.md` 的 *Web UI Remote Update* 节。简述:

1. 把 `web/`(含所有 `*.gz`)托管到任一 HTTP 服务器,例如 `http://192.168.1.50/sunbox/`。
2. 生成清单 `manifest.json`(含每个 `.gz` 的 path / 绝对 url / size / sha256 / encoding):

   > **格式规范见 [`MANIFEST_SPEC.md`](./MANIFEST_SPEC.md)**——可手写或用任意工具生成,不强制走 ps1 脚本。

   ```powershell
   powershell tools/gen_web_manifest.ps1 -BaseUrl http://192.168.1.50/sunbox
   ```

   把生成的 `web/manifest.json` 一并放到服务器上。

3. 配置设备并触发检查:

   ```
   POST /api/webui/config   {"manifestUrl":"http://192.168.1.50/sunbox/manifest.json","intervalMin":60}
   POST /api/webui/check    # 立即拉取;GET /api/webui 看 state/lastResult
   ```

> 设备按 manifest 的 `version` 判断是否更新;下载到 **RAM**,重启后丢失(开机/轮询自动重新检查)。
> 资源路径映射与 `gen_web_assets.ps1` 完全一致(同一 `Get-UrlPath`),改了 hash 文件名无需改任何代码。
> `gen_web_manifest.ps1` 是纯 ASCII(避免 PowerShell 5.1 的 GBK 乱码问题)。
