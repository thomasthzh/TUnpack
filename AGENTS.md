# T解压

先读 `docs/ai/progress.md`、`docs/ai/tasks.md`，按 `requirements-and-route.md` 和 `project-standards.md` 继续。
保留上一级目录的 OnlyUnzip、密码库、历史和其他工具原样。最多两个子代理，只读调研或审查。
本项目只有一套 C++ 原生实现。未经针对实际文件操作的确认，不运行删除用户文件的命令。
用户已明确禁止 CU：不使用任何桌面/浏览器自动操作。通过命令行、文件检查、资源验证和测试程序验证。
真实测试源为 <CORPUS_ROOT>。所有真实样本必须保留原文件，输出独立放到 <CORPUS_OUTPUT>，密码读取本机 OnlyUnzip 的已有导出文本，不打印密码或另写明文副本。

## 自动化 PR / Stitch Loop 约束
- 本项目依赖 Windows 原生 DPAPI、`7z.dll` 与 `bit7z`；Linux harness 只能作为辅助验证，不能替代 `.github/workflows/ci.yml`（`windows-latest` MSVC 编译与真实 DPAPI/bit7z 测试）。
- `PasswordBook` 持久化必须保持“串行写事务 + 并发读快照”（固定锁序 `saveMutex_ -> mutex_`），DPAPI/写入全部成功后才原子发布 `entries_`，严禁在失败回滚中覆盖后续快照。
- 涉及明文缓冲区的路径必须使用 RAII 清理（`LocalFree` + 擦除）与 `DWORD` 长度边界校验。
- 并行自动化 PR 请按不相交目录拆分：`src/passwords.*`（密码本与提示缓存）、`src/core.*`（识别与解压引擎）、`src/ui_*`（模型与布局），避免同时改动 `src/core.cpp` 与 `src/passwords.cpp`。
