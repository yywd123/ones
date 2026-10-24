# uACPI（vendored）

- origin: https://github.com/uACPI/uACPI
- commit: 9c9b26d6291a1cdd9014cc5bb6b03e596697cbfd
- license: MIT（见 `LICENSE`）
- content: `source/`、`include/`、`LICENSE`、`README.md`

从 Zero 旧 submodule 的对象库导出，保持与 Zero 曾使用的 pin 一致。第三方源码不修改；
升级必须更换 commit、重跑 host 证据并更新本文件与 `tools/verify_firmware_bootstrap.py` 的 `PIN`。
