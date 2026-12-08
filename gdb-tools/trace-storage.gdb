# ============================================================================
#  BusTub 存储层 / MVCC / 事务 —— 带参数跟踪
#
#  和 trace-functions.gdb 的区别：这个脚本不仅打印"调用了什么函数"，还把
#  每一层的关键实参打出来（页号、RID、TupleMeta 时间戳、B+Tree key…），
#  用来看"一条事务型 SQL 到底怎么一步步落到页和版本链上"。
#
#  用法（在任意工作目录）：
#      gdb -q -batch -x gdb-tools/trace-storage.gdb \
#          -ex "run < C:/path/to/x.sql" \
#          --args ../bin/bustub-shell.exe
#  或者交互式：
#      gdb -q -x gdb-tools/trace-storage.gdb --args bin/bustub-shell.exe
#      (gdb) run < txn.sql
#
#  输出走 stderr，SQL 结果走 stdout，可以分开重定向。
# ============================================================================

set pagination off
set confirm off
set print elements 0
set print pretty off
set breakpoint pending on
set width 0
set height 0

# std::string / std::vector 的美化打印（不然 sql 参数只会打出一堆 _M_dataplus）
python
import sys, glob, warnings
warnings.filterwarnings("ignore")
for _d in glob.glob("C:/mingw/mingw-w64-gcc-*/share/gcc-*/python"):
    if _d not in sys.path:
        sys.path.insert(0, _d)
    try:
        from libstdcxx.v6.printers import register_libstdcxx_printers
        register_libstdcxx_printers(None)
        break
    except Exception:
        pass
end

python
import gdb, sys

_n = {"i": 0}


def ev(expr):
    """安全求值：取不到就返回 <...>，绝不让脚本中断。"""
    try:
        v = gdb.parse_and_eval(expr)
        # 引用类型（如 const std::string &）直接 str() 只会打印地址，要先解引用
        while v.type.code in (gdb.TYPE_CODE_REF, gdb.TYPE_CODE_RVALUE_REF):
            v = v.referenced_value()
        return str(v).replace("\n", " ")
    except Exception as e:
        return "<%s>" % str(e).split("\n")[0][:40]


# (断点位置, [要打印的实参表达式], 备注)
TARGETS = [
    # ---- 语句锚点：每条 SQL 一行，写明 sql 文本 + 事务号 + 快照时间戳 ----
    ("bustub::BusTubInstance::ExecuteSqlTxn",
     ["sql", "txn->txn_id_", "txn->read_ts_._M_i", "txn->state_"], "▶ SQL 语句"),
    # ---- SQL 流水线 ----
    ("bustub::Binder::ParseAndSave", [], "解析 SQL"),
    ("bustub::Planner::PlanQuery", [], "生成逻辑计划"),
    ("bustub::Optimizer::Optimize", [], "优化"),
    ("bustub::ExecutorFactory::CreateExecutor", [], "构建执行器"),
    # ---- 事务 ----
    ("bustub::TransactionManager::Begin", ["isolation_level"], "开启事务"),
    ("bustub::TransactionManager::Commit",
     ["txn->txn_id_._M_i", "txn->read_ts_._M_i", "txn->commit_ts_._M_i", "txn->state_._M_i"], "提交事务"),
    ("bustub::TransactionManager::Abort", ["txn->txn_id_._M_i", "txn->state_._M_i"], "回滚事务"),
    # ---- 算子 ----
    ("bustub::InsertExecutor::Next", ["batch_size"], "INSERT 算子"),
    ("bustub::UpdateExecutor::Next", ["batch_size"], "UPDATE 算子"),
    ("bustub::DeleteExecutor::Next", ["batch_size"], "DELETE 算子"),
    ("bustub::IndexScanExecutor::Next", ["batch_size"], "索引扫描算子"),
    ("bustub::SeqScanExecutor::Next", ["batch_size"], "顺序扫描算子"),
    ("bustub::ProjectionExecutor::Next", ["batch_size"], "投影算子"),
    ("bustub::FilterExecutor::Next", ["batch_size"], "过滤算子"),
    # ---- 表堆（MVCC 写入口）----
    ("bustub::TableHeap::InsertTuple", ["meta.ts_", "meta.is_deleted_", "tuple.rid_"], "表堆插入元组"),
    ("bustub::TableHeap::GetTuple", ["rid"], "表堆读取元组"),
    ("bustub::TableHeap::UpdateTupleInPlace", ["meta.ts_", "meta.is_deleted_", "rid"], "表堆就地更新"),
    ("bustub::TableHeap::UpdateTupleMeta", ["meta.ts_", "meta.is_deleted_", "rid"], "只改元数据"),
    # ---- MVCC 核心 ----
    ("bustub::GetTupleAndUndoLink", ["rid"], "取元组 + undo 链接"),
    ("bustub::UpdateTupleAndUndoLink",
     ["rid", "meta.ts_", "undo_link._M_payload._M_value.prev_txn_",
      "undo_link._M_payload._M_value.prev_log_idx_"], "写元组 + 新 undo 链接"),
    # ---- 索引 ----
    ("bustub::BPlusTree<bustub::GenericKey<4u>, bustub::RID, bustub::GenericComparator<4u>, 0>::Insert",
     ["key", "value"], "B+Tree 插入(int 主键)"),
    ("bustub::BPlusTree<bustub::GenericKey<4u>, bustub::RID, bustub::GenericComparator<4u>, 0>::GetValue",
     ["key"], "B+Tree 查找(int 主键)"),
    ("bustub::BPlusTree<bustub::GenericKey<4u>, bustub::RID, bustub::GenericComparator<4u>, 0>::Remove",
     ["key"], "B+Tree 删除(int 主键)"),
    # ---- 缓冲池 ----
    ("bustub::BufferPoolManager::NewPage", [], "缓冲池新建页"),
    ("bustub::BufferPoolManager::FetchPage", ["page_id"], "缓冲池取页"),
]


class T(gdb.Breakpoint):
    def __init__(self, spec, exprs, note):
        super().__init__(spec, internal=False)
        self.silent = True
        self.exprs = exprs
        self.note = note

    def stop(self):
        _n["i"] += 1
        args = ", ".join("%s=%s" % (e, ev(e)) for e in self.exprs)
        sys.stderr.write("[%4d] %-28s %s\n" % (_n["i"], self.note, args))
        sys.stderr.flush()
        return False


_ok = 0


def setup():
    """布点。如果此刻还没加载可执行文件（No symbol table），就等 new_objfile 事件。"""
    global _ok
    if _ok > 0:
        return _ok
    n = 0
    for _spec, _exprs, _note in TARGETS:
        try:
            T(_spec, _exprs, _note)
            n += 1
        except Exception as _e:
            msg = str(_e).split("\n")[0]
            if "No symbol table" in msg:
                return 0  # 还没加载文件，整体推迟
            gdb.write("[trace-storage] 跳过 %s (%s)\n" % (_note, msg[:60]))
    _ok = n
    gdb.write("[trace-storage] 已布点 %d 个断点，现在 run < 你的.sql\n" % n)
    return n


if setup() == 0:
    gdb.events.new_objfile.connect(lambda _ev: setup())
    gdb.write("[trace-storage] 等待可执行文件加载后自动布点…\n")
end
