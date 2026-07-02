# Web UI Manifest 规范

本文件定义 **Web UI 远程热更新**所用的 `manifest.json` 文件格式。
任何项目只要按本规范产出 `manifest.json` 并用 HTTP 托管，支持该机制的设备即可按需拉取更新——
**不必依赖 SunBox 自带的 `gen_web_manifest.ps1` 脚本**，手写或用任意语言/工具生成都行。

> 机制简介：设备拉取 manifest → 比对 `version` → 下载 `assets[]` 中列出的文件到内存 → 校验 → 替换内置 UI。
> 详细设备侧行为见设备项目的 API 文档（SunBox 见 `API.md` 的 *Web UI Remote Update* 节）。

---

## 1. 文件

- **名称**：`manifest.json`（命名可自定义，设备端通过配置的 `manifestUrl` 指向它）。
- **格式**：UTF-8 编码的 JSON，根对象为 `{ }`。
- **大小**：建议 < 8 KB（设备解析缓冲有上限）。
- **传输**：必须用 **HTTP**（`http://`）托管。HTTPS 不在标准支持范围内。

---

## 2. 字段规范

### 顶层字段

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `version` | string | ✅ 必填 | 资源版本号。**任意字符串**（如 `"20260702-1"`、`"v1.2.0"`、commit hash）。设备只比对是否相等：变了就重新下载全部资源，没变就跳过。每次发布新资源务必 bump 这个值。 |
| `assets` | array&lt;object&gt; | ✅ 必填 | 资源条目列表，至少 1 项。设备按数组顺序逐个下载。 |

### `assets[]` 字段

| 字段 | 类型 | 必填 | 默认 | 说明 |
|---|---|---|---|---|
| `path` | string | ✅ 必填 | — | 请求路径，即设备端服务的 URL path。如 `"/"`（首页）、`"/assets/index.css"`。**必须以 `/` 开头**。映射规则见 §3。 |
| `url` | string | ✅ 必填 | — | 该资源 gzip 文件的**绝对下载地址**，如 `"http://192.168.1.50/sunbox/assets/index-x.css.gz"`。**必须 `http://` 开头**。可与 manifest 不同源（CDN 也可）。 |
| `size` | integer | ✅ 必填 | — | `url` 所指文件的**字节数**。设备下载后用此值校验下载是否完整，必须精确。 |
| `sha256` | string | ❌ 可选 | （不校验） | 文件 SHA-256 摘要，**小写十六进制**（64 字符）。提供则设备下载后校验，不符拒绝更新。计算规范见 §4。 |
| `encoding` | string | ❌ 可选 | `"gzip"` | 内容编码。目前只支持 `"gzip"`（省略时按 gzip 处理）。设为 `"gzip"` 时，设备响应请求会带 `Content-Encoding: gzip` 头，把 `url` 的字节**原样透传**。 |

> **MIME 不在 manifest 里声明**。设备按 `path` 的扩展名自行推断（规则见 §5）。

---

## 3. `path` 映射规则

`path` 是设备端服务的 URL，与文件名解耦——这样带 hash 的产物名（如 Vite 的 `index-AbCd.js`）也能映射到固定路径。约定：

- 入口 HTML 固定用 `"/"`（不是 `"/index.html"`）。
- 其他资源用其相对站点的路径，如 `"/assets/index-x.css"`、`"/favicon.ico"`。
- `path` 必须以 `/` 开头，且在同一 manifest 内**唯一**。

> **注意 `path` 与 `url` 的区别**：`path` 是浏览器请求设备时的路径（无 `.gz`），`url` 是设备去服务器下载的实际 gzip 文件（通常带 `.gz` 后缀）。两者不必相同。

---

## 4. `sha256` 计算规范

**对 `url` 指向的那份字节流（即 gzip 文件本身）计算 SHA-256**，不是对解压后的原始内容算。

```
sha256 = SHA-256( url 指向文件的完整字节 )
```

- 输出为 64 个小写十六进制字符（`a`–`f`，不是大写）。
- 因为设备下载的就是 `url` 的字节并原样校验，所以摘要必须基于同一批字节。

**生成方法**（任选其一，结果一致）：

```bash
# Linux / macOS / Git Bash / WSL
sha256sum path/to/file.css.gz
# 输出形如: c78d06a8d99...  file.css.gz  → 取前 64 位即为 sha256 值

# Windows PowerShell
(Get-FileHash path\to\file.css.gz -Algorithm SHA256).Hash.ToLower()

# Python
python -c "import hashlib;print(hashlib.sha256(open('file.css.gz','rb').read()).hexdigest())"

# Node.js
node -e "const fs=require('fs');const c=require('crypto');console.log(c.createHash('sha256').update(fs.readFileSync('file.css.gz')).digest('hex'))"
```

---

## 5. MIME 推断规则（设备端，供参考）

设备按 `path` 扩展名（大小写不敏感）推断 MIME，规则如下（不在 manifest 声明）：

| 扩展名 | MIME |
|---|---|
| `path == "/"` 或 `.html`/`.htm` | `text/html` |
| `.css` | `text/css` |
| `.js` | `application/javascript` |
| `.json` | `application/json` |
| `.svg` | `image/svg+xml` |
| `.png` | `image/png` |
| `.jpg`/`.jpeg` | `image/jpeg` |
| `.ico` | `image/x-icon` |
| `.woff2` | `font/woff2` |
| `.woff` | `font/woff` |
| 其他 | `application/octet-stream` |

---

## 6. 托管要求

- 用任意**静态 HTTP 服务器**（nginx / Apache / GitHub Pages / 对象存储 / `python -m http.server`）托管。
- 把 gzip 文件（及 manifest 本身）放到服务器上，`url` 字段填它们的可访问绝对地址。
- 服务器需支持 **range / 大文件传输**一般没问题；只要能被普通 `GET` 取到即可。
- 服务器**不需要**配置 `Content-Encoding: gzip`——设备不依赖服务器的响应头，它只下载原始字节并自行按 `encoding` 字段标注。

---

## 7. 设备端行为契约（供设备实现方参考）

兼容本规范的设备应实现以下行为：

1. **版本比对**：取 manifest 的 `version`，与本地已记录版本字符串比对；相等则视为无需更新，跳过下载。
2. **逐项下载**：按 `assets[]` 顺序下载，每个用一次网络事务（非阻塞），不阻塞主循环。
3. **校验**：下载字节数必须等于 `size`；若提供 `sha256` 则必须匹配。任一不符即整体失败、保留旧资源。
4. **原子应用**：全部下载校验通过后，一次性替换服务用的资源集合，避免半更新状态。
5. **透传**：服务请求时，命中某条 `path` 则原样返回其字节，带 `Content-Encoding`（当 `encoding=="gzip"`）与推断的 MIME。
6. **回退**：未被 manifest 覆盖的 path，回退到设备内置资源（如有）。

---

## 8. 完整示例

```json
{
  "version": "20260702-1",
  "assets": [
    {
      "path": "/",
      "url": "http://192.168.1.50/sunbox/index.html.gz",
      "size": 543,
      "sha256": "ff5517241e21a299156f9c8f2880b9a139e1d878b6e736f009e6abc42db770d0",
      "encoding": "gzip"
    },
    {
      "path": "/assets/index-C2VtJ0GX.css",
      "url": "http://192.168.1.50/sunbox/assets/index-C2VtJ0GX.css.gz",
      "size": 4283,
      "sha256": "c78d06a8d99229c06974db70a30a58fe42cae8a44dfcaf282cb22b7da73d93af",
      "encoding": "gzip"
    },
    {
      "path": "/assets/index-P9HrwScv.js",
      "url": "http://192.168.1.50/sunbox/assets/index-P9HrwScv.js.gz",
      "size": 32812,
      "sha256": "219ab05ef13cbc205b6c64de2a3f8f37080f3545b9cc3b96d9aae45dd9e902d2",
      "encoding": "gzip"
    }
  ]
}
```

### 最小示例（省略可选字段）

`sha256` 和 `encoding` 都可省略（省略 `encoding` 即按 gzip，省略 `sha256` 即不校验）：

```json
{
  "version": "v1",
  "assets": [
    { "path": "/", "url": "http://10.0.0.5/ui/index.html.gz", "size": 543 }
  ]
}
```

---

## 9. 如何生成 manifest（不依赖 ps1 脚本）

拿到一组 `.gz` 文件后，手写或用任何脚本生成即可。要点：

1. **算 size**：每个 `.gz` 的字节数。
2. **算 sha256**：对 `.gz` 字节算（见 §4）。
3. **定 path**：按你的站点结构去掉 `.gz` 后缀；`index.html` → `"/"`。
4. **定 url**：把 `.gz` 文件的绝对 HTTP 地址填上。
5. **定 version**：起一个版本字符串，发新版时改它。

示例（Python，遍历目录自动生成）：

```python
import hashlib, json, os

BASE = "http://192.168.1.50/sunbox"
WEB  = "./web"

def path_for(rel):
    rel = rel.replace("\\", "/")
    if rel.endswith(".gz"): rel = rel[:-3]
    if rel in ("index.html", "index.htm"): return "/"
    return "/" + rel

assets = []
for root, _, files in os.walk(WEB):
    for f in files:
        if not f.endswith(".gz"): continue
        full = os.path.join(root, f)
        rel  = os.path.relpath(full, WEB).replace("\\", "/")
        data = open(full, "rb").read()
        assets.append({
            "path":   path_for(rel),
            "url":    f"{BASE}/{rel}",
            "size":   len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
            "encoding": "gzip",
        })

manifest = {"version": "v1", "assets": assets}
json.dump(manifest, open(f"{WEB}/manifest.json", "w"), indent=2, ensure_ascii=False)
print(json.dumps(manifest, indent=2))
```

> SunBox 附带的 `tools/gen_web_manifest.ps1` 即按本规范实现，可作为 PowerShell 参考实现；
> 但生成 manifest **不强制使用它**，任何符合本规范的输出都兼容。
