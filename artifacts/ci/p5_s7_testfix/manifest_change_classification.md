# 相对 S7 source_manifest_final.sha256 的变化分类
# S7 final manifest: 79452257538d876143e8d966e23cf57bd8f819f4137859dd4bdebf31fb69f75d  files=585
# postfix manifest:  e724edb13ba206e99879a7198d26239b88968373c190ae084cc0ccd88c8974e8  files=587

## changed（同路径、内容变化）
- test/replica/replica_app_test.cpp
    S7:  622772eba9d35663a95ffc38e0971e63659022a2226fc84cdc637c87f1288d65
    now: 0e773fc0401fde7c3f5e1a4f902c0db96d185c949c5e2dea70ee3e0669043c61
- test/replica/s4_lifecycle_regression_test.cpp
    S7:  1b57b815308e01dc68d8255e10509b04e2e5f0e120245de1a1042be462fc1f5b
    now: c6c2c68ca0101a9ca76c71a877e9e787010dae4a482b2f24756dcfa5c445275b

## added（相对 S7 新增）
- scripts/linux/verify_phase5.sh
- scripts/phase5/verify_phase5.py

## removed（相对 S7 缺失）
