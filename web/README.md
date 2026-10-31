# web/ —— 预压缩前端资源

本目录存放 **已经 gzip 压缩好**的静态资源。固件不会在这里做压缩,直接把字节编进
flash(PROGMEM),请求时按 `Content-Encoding: gzip` 原样发出。

前端源码在独立仓库 `SunBoxApp`(Vue 3 + Vite)。在那边运行 `npm run export:firmware`,
会构建并把 `dist/**/*.gz` 复制到这里(先删掉这里旧的 `*.gz`)。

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

## 不重烧固件更新网页(网页上传)

除了编进固件,也可以在浏览器里直接上传本目录,覆盖内置 UI(存 LittleFS,断电不丢):

1. 打开 `http://<设备IP>/update`。
2. 在“网页 UI”一栏选择本 `web/` 文件夹,点“上传网页”。页面只上传其中的 `*.gz`,
   路径映射与 `gen_web_assets.ps1` 相同(`web/` 为根,去掉 `.gz`,`index.html` → `/`)。
3. 全部上传成功后才整体替换;中途失败时原网页保持不变。“恢复固件内置网页”可删除已上传的版本。

> 设备需要用项目里的 `partitions.csv` 经 USB 烧录过一次(提供 384KB LittleFS,与温湿度历史共用)。
> 上传过程中新旧两份网页会同时存在,网页总大小建议控制在 150KB 以内。接口细节见 `API.md` 的 *Web UI upload sequence* 节。
