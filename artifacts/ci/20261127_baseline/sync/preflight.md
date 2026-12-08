T02 preflight evidence

- Windows repo: C:\Users\Administrator\Desktop\bustub-master
- WSL mirror: /home/administrator/bustub (Ubuntu, WSL2, 16 vCPU, 15 GiB RAM)
- Sync: powershell -NoProfile -ExecutionPolicy Bypass -File scripts/windows/sync_to_wsl.ps1 (src test tools scripts CMakeLists.txt) at 2026-11-27 08:54:32
- Docs additionally synced: tar -cf - docs | tar -xf - -C /home/administrator/bustub (so lint_docs reflects current Windows docs)
- Pre-run configure: cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -> OK
- Pre-run full default build: cmake --build build-linux -j16 -> OK (tools relinked 08:53)
- log_recovery_test: target exists; built explicitly at 08:53 (missing from ci.sh TARGETS=38)
