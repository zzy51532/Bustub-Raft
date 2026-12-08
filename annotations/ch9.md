@@ENTRY
@@LINE 6854
@@ANCHOR **📖 代码解读**
@@EXTRA if ((idx & split_bit_mask) == (new_bucket_idx & split_bit_mask)) { ... }
**📖 代码解读**

- **做什么**：给出分裂桶时用的两个掩码——一个认出"哪些目录项和旧桶是同一簇"，一个挑出"该改指向新桶的那一半"。
- **逐行**：
  - `const uint32_t split_bit_mask = local_depth_mask + 1;` —— `local_depth_mask` 是低 `local_depth` 位全 1（深度 2 就是 `0b11`），加一正好进位成"新分裂出来的那一位"（`0b100`）；写成 `1 << local_depth` 等价，这里省了一次移位。
  - `(idx & local_depth_mask) == (new_bucket_idx & local_depth_mask)` —— 只比低位。低位相同的目录项本来就指向同一个桶，是一整簇，分裂后这一簇都要跟着改局部深度。
  - `(idx & split_bit_mask) == (new_bucket_idx & split_bit_mask)` —— 再看新位：这一位相同的那一半继续指旧桶，另一半改指新桶。
- **易错点**：`split_bit_mask` 是一个"孤立的 1"，`&` 出来的结果只可能是 0 或它自己，所以写 `(idx & split_bit_mask) == 1` 只有第 0 位才成立；低位相同、高位不同的目录项必须靠 `& mask` 收敛，直接拿 `idx == new_bucket_idx` 比会漏掉一整簇。顺带纠一处：正文说 `BUCKET_SIZE = 50` 是桶的默认容量，我在 `src/` 里除 `config.h:60` 的定义处没找到任何使用点，容器第三个构造参数的默认值是 `HTableBucketArraySize(sizeof(std::pair<K,V>))`（按页大小算，`GenericKey<8>` + `RID` 是 511 条），50 这个数别当容量用。
@@END

@@ENTRY
@@LINE 6891
@@ANCHOR **📖 代码解读**
@@EXTRA }
**📖 代码解读**

- **做什么**：一次点查走三层页——头页定目录、目录定桶、桶里线性找一个 key。
- **逐行**：
  - `const uint32_t hash = Hash(key);` —— 三层共用这一个 32 位哈希；`int` 那档有个恒等哈希的特化（直接返回 key），测试里靠它精确控制落在哪个桶。
  - `HashToDirectoryIndex(hash)` 走的是 `hash >> (32 - max_depth_)`，取**高位**；而目录页里选桶的 `HashToBucketIndex` 是 `hash & ((1<<gd)-1)`，取**低位**。两套位不重叠，才不会互相打架。
  - 三个 `ReadPageGuard` 全在同一个作用域里——头页、目录页、桶页同时钉住，中途目录不会被并发翻倍拆掉。反过来，如果为了"早点放锁"把它们塞进 `{}`，后面拿到的 `directory_page_id` 可能已经过期。
  - `V value{}` 加 `result->push_back(value)` —— `Lookup` 靠出参回值、靠 bool 表示找到没有；`result` 是 vector 是因为接口层面允许一个 key 对应多条。
- **易错点**：两处 `INVALID_PAGE_ID` 的提前返回别省（目录还没建、桶还没建都会走到这里）；头页这一层用的是 `ReadPage`，而线性探测那份实现同一个位置用的是 `WritePage`（`NumBlocks()` / `GetBlockPageId()` 不是 const 成员），两份实现对照着看很容易串。
@@END

@@ENTRY
@@LINE 6927
@@ANCHOR **📖 代码解读**
@@EXTRA }
**📖 代码解读**

- **做什么**：把插入拆成"该建的页先建出来"和"桶装满了再分裂"两件事，伪码把分裂细节省略了。
- **逐行**：
  - `if (目录页不存在) return InsertToNewDirectory(...)` —— 空表第一次插入；它内部接着调 `InsertToNewBucket`，所以一次就把目录和桶都建好。
  - `if (桶页不存在) return InsertToNewBucket(...)` —— 目录项有了但桶还没有（同一个目录页里不同下标可能指着同一个桶，也可能还没指向任何桶）。
  - 注释里 `if (bucket->Insert(...)) return true;` 和真代码不一样：真代码先判 `!bucket->IsFull()` 再调 `Insert`。因为 `ExtendibleHTableBucketPage::Insert` 遇到**重复 key** 也返回 false，不先把"满"和"重复"分开，就分不清该不该分裂。
  - 注释里"桶满了 → 分裂"那一段，真代码还多做一件容易漏的事：先把 `old_local_depth` 和 `local_depth_mask` 存下来，因为 `UpdateDirectoryMapping` 会改写局部深度，事后再取就晚了。
- **易错点**：拿"`Insert` 返回 false"当桶满的信号，会把重复插入也当成要分裂；还有这份实现**只分裂一次**——`ld == gd` 时翻一次目录、分一次桶就把条目按新位分完，插不进去就直接返回 false，我没看到"分裂后还满就递归再分裂"的循环，这点和常见教学描述不同。
@@END

@@ENTRY
@@LINE 6965
@@ANCHOR **📖 代码解读**
@@EXTRA }
**📖 代码解读**

- **做什么**：两个补页函数——一个补目录页、一个补桶页，目录和桶都是"用到才建"。
- **逐行**：
  - `new_directory->Init(directory_max_depth_)` —— 这个参数只是**上限**：`Init` 里把 `global_depth_` 置 0，所以新目录一开始只有 1 个目录项、局部深度全是 0；后面的 `IncrGlobalDepth()` 才会翻倍（那里有 assert 挡住越界）。
  - `header->SetDirectoryPageId(directory_idx, new_directory_page_id)` —— 头页按 hash 高位分槽、一槽一个目录页，这一步之前这个槽一直是 `INVALID_PAGE_ID`。
  - `return InsertToNewBucket(new_directory, new_directory->HashToBucketIndex(hash), ...)` —— 建完目录立刻建桶，留个空目录项没用。
  - `directory->SetLocalDepth(bucket_idx, directory->GetGlobalDepth())` —— 新桶局部深度直接等于当前全局深度：它只被一个目录项指着，是"独占"状态；`ld == gd` 也正是它下次再满就必须翻目录的原因。
- **易错点**：`bucket_idx` 必须用**新目录**算（`HashToBucketIndex` 依赖 `global_depth_`）；`SetLocalDepth` 形参是 `uint8_t` 而 `GetGlobalDepth()` 返回 `uint32_t`，这里收窄没事（深度上限 9），但别照抄到别处。
@@END

@@ENTRY
@@LINE 6993
@@ANCHOR **📖 代码解读**
@@EXTRA }
**📖 代码解读**

- **做什么**：一个桶分裂完之后，把目录里所有跟它相关的项一次性理顺——改局部深度、改桶指针。
- **逐行**：
  - `for (idx = 0; idx < directory->Size(); idx++)` —— 遍历的是**分裂后**的目录大小（翻倍发生在调用之前），所以新出现的那一半目录项也在扫描范围里。
  - `(idx & local_depth_mask) == (new_bucket_idx & local_depth_mask)` —— 用的是分裂**前**的低位掩码，认"同一簇"。调用方把旧掩码传进来是刻意的：传成新深度算出来的掩码就一个都匹配不上。
  - `directory->SetLocalDepth(idx, new_local_depth)` —— 一簇里所有项统一 +1，这样才对得上 `VerifyIntegrity` 那条"同一个 bucket_page_id 的目录项局部深度必须相同"。
  - `SetBucketPageId(idx, new_bucket_page_id)` 只在"新位也为 1"时执行，另一半继续指旧桶。
- **易错点**：这个函数是**全目录扫一遍**的 O(2^gd)。一个桶的局部溢出会让整个目录跟着一起变贵，这就是"目录翻倍是全局代价"的由来——`gd` 可能明显大于 `log2(桶数/单桶容量)`；另外 `new_bucket_idx` 要传**新桶**的下标，传旧桶下标会把新页号写进反过来的那一半，`VerifyIntegrity` 会直接 assert 死。
@@END

@@ENTRY
@@LINE 7019
@@ANCHOR **📖 代码解读**
@@EXTRA }
**📖 代码解读**

- **做什么**：把旧桶里"按新分裂位该归新桶"的条目搬过去，旧桶只留剩下的。
- **逐行**：
  - `uint32_t old_size = old_bucket->Size();` —— 先把个数存下来。搬走条目会让 `Size()` 变小，拿实时的 `Size()` 当循环上界会漏扫后面的条目。
  - `if ((Hash(key) & split_bit_mask) == (new_bucket_idx & split_bit_mask))` —— 重新哈希这个 key 再看新位，而不是复用目录下标：一个目录项代表"低位相同的整簇"，只有 key 自己的哈希能决定它属于哪一半。
  - `new_bucket->Insert(...); old_bucket->RemoveAt(i); i--; old_size--;` —— `RemoveAt` 把后面的元素整体前移（顺序数组），所以第 `i` 位已经被下一个元素顶上，`i--` 配合 `i++` 把游标留在原位；`old_size--` 让上界跟着缩。这三步少任何一步都会漏条目或重复搬。
- **易错点**：`new_bucket->Insert` 的返回值这里被丢掉了。正常情况新桶只接一半、装得下，但要是旧桶里所有 key 的第 `local_depth` 位恰好一样，条目就会全往新桶塞；塞不下时 `Insert` 返回 false，而 `RemoveAt` 照样执行，那条记录就**静默没了**——我读代码没找到对这个返回值的检查。
@@END

@@ENTRY
@@LINE 7052
@@ANCHOR **📖 代码解读**
@@EXTRA }
**📖 代码解读**

- **做什么**：删除就是"三层定位到桶，再在桶里删一个 key"，没有桶合并、也没有目录收缩。
- **逐行**：
  - 前两步跟 `GetValue` 一样用 `ReadPage`（头页、目录页只读），只有桶页换成 `WritePage`——三层里只有桶的内容会变。
  - `return bucket->Remove(key, cmp_)` —— 桶内是连续数组，`RemoveAt` 把后面元素前移、`size_` 减一，不留空洞，所以这里不需要墓碑。
  - 找不到 key 就返回 false；索引封装那边的 `DeleteEntry` 连这个返回值都不看。
- **易错点**：**这份实现没有回缩**——`CanShrink()` / `DecrGlobalDepth()` / `GetSplitImageIndex()` 在目录页里都写好了，但我没找到调用点，所以 `global_depth_` 只增不减，删空了目录也不会变小；还有类注释写着 "Non-unique keys are supported"，可 `ExtendibleHTableBucketPage::Insert` 见到相同 key 直接返回 false、`Lookup` 也只回第一条，同 key 的第二条记录其实插不进去——注释和实现不一致，我按实现为准。
@@END

@@ENTRY
@@LINE 7127
@@ANCHOR **📖 代码解读**
@@EXTRA //   建一个更大的新表（新 header + 新块页），把所有存活 (key, value) 重新插入，再删掉旧块页
**📖 代码解读**

- **做什么**：把线性探测的查、插、删、扩容四件事压成几句伪码，先看接口再看实现。
- **逐行**：
  - 真代码里"起始槽位"是**全局槽号** `hash % num_buckets`，再拆成 `block_index = current / BLOCK_ARRAY_SIZE`、`slot = current % BLOCK_ARRAY_SIZE`——探测链是跨块页的，绕回表头靠 `% num_buckets`。
  - `occupied_`（这格写过没有）和 `readable_`（这条还活着）必须两个都要：删除只清 `readable_`、`occupied_` 保持 1，查找时遇到 `!IsOccupied(slot)` 才 `break`。要是删除把 `occupied_` 也清了，被挤到后面的同 hash 记录就再也找不到了。
  - 插入复用墓碑槽位：`block->Insert(slot, key, value)` 先用 `compare_exchange_strong` 抢 `occupied_` 的那一位，抢到才写数据、再置 `readable_`，所以同一条槽位不会被两个人同时写。
  - `Resize` 那句注释要补全：真代码新建一个**新 header 页 + 一批新块页**，按新长度把存活记录全部重哈希插一遍，再把旧块页和旧 header 页 `DeletePage` 掉，最后把成员 `header_page_id_` 换成新的；换表期间它持 `table_latch_` 写锁，而查/插/删只拿读锁。
- **易错点**：Header 页的 `size_` **不是块数**（`NumBlocks()` 读的是 `next_ind_`，`AddBlockPageId` 往它后面追加；`size_` 是存活 KV 条数，插入 +1、删除 −1）；另外 §9.2.1 那张图把数据画到另一个 `HashTableBucketPage` 里是错的——`HashTableBlockPage` 自己就带 `MappingType array_[1]` 存数据，`hash_table_bucket_page.h` / `hash_table_directory_page.h` 只被各自的 .cpp 引用（页面测试里的 include 还是注释掉的），`linear_probe_hash_table.h` 只 include 了 header 页和 block 页，那两个类是历史遗留、当前链路没用到。删空也不会缩表。
@@END

@@ENTRY
@@LINE 7174
@@ANCHOR **📖 代码解读**
@@EXTRA void ...::ScanKey(const Tuple &key, std::vector<RID> *result, Transaction *transaction) { /* GetValue 转发 */ }
**📖 代码解读**

- **做什么**：把 `Index` 抽象的 `Tuple + RID` 接口翻译成容器要的 `KeyType + ValueType`，中间只干两件事——元组变定长键、RID 当值。
- **逐行**：
  - `KeyType index_key; index_key.SetFromKey(key);` —— `GenericKey<N>::SetFromKey` 就三行：`memset(data_, 0, N)` 再 `memcpy(data_, tuple.GetData(), tuple.GetLength())`。它不是按键 schema 挑列，而是把**元组前 N 字节连物理布局一起**拷进定长缓冲，所以索引列必须是元组的前缀（列裁剪那章"只裁尾部列"的限制就出在这里）。
  - 键比较走 `GenericComparator<N>`：逐列 `ToValue` 再从 `Value` 上调 `CompareLessThan` / `CompareGreaterThan`，**不是 memcmp**。所以键里出现 `VECTOR` 列时，比较会撞上 `VectorType` 的 `UNIMPLEMENTED`。
  - 变长列在元组里只占 4 字节相对偏移，真身（`uint32` 长度 + 数据）在元组尾部，这是 `tuple.cpp` 的序列化顺序：`(1,'alice',90)` = 4+4+4 的固定区 + 4+6 的尾部（`alice\0` 算 6 字节）= 22 字节，`(2,'bob',85)` = 12+4+4 = 20 字节；我按这段代码算过一遍，和文档里那组实测数对得上。
  - `container_->Insert(index_key, rid, transaction)` 和 `container_.GetValue(index_key, result, transaction)` —— RID 就是容器的 `ValueType`，`std::vector<RID> *result` 直接接到 `GetValue` 的出参上，不做转换，所以一次查询能回多个 RID。
- **易错点**：`SetFromKey` 拷的是**元组字节**而不是"列的值"，键 schema 和元组前缀不一致时比较的是别的字节；`ScanKey` 不看 `GetValue` 的返回值，调用方得靠 `result` 是否为空判断命中（索引扫描还要再过一遍 MVCC 可见性）。
@@END

@@ENTRY
@@LINE 7199
@@ANCHOR **📖 代码解读**
@@EXTRA enum TypeId { INVALID = 0, BOOLEAN, TINYINT, SMALLINT, INTEGER, BIGINT, DECIMAL, VARCHAR, TIMESTAMP, VECTOR };
**📖 代码解读**

- **做什么**：把 9 种类型的编号钉在一处，`Type::k_types[]` 靠下标直接索引。
- **逐行**：
  - 只给 `INVALID = 0` 赋值，后面顺延成 `BOOLEAN=1 … VECTOR=9`，正好对上 `type.cpp` 里 `k_types[]` 的初始化顺序（`new Type(INVALID), new BooleanType(), … , new VectorType()`）。
  - `Type::GetInstance(id)` 就是 `k_types[id]` 返回裸指针（单例，`new` 出来一直不释放），所以 `Value` 上每个比较、算术、序列化都是"查表 + 一次虚调用"。
  - `VECTOR` 加在**末尾**而不是插中间——插中间会把后面所有枚举值平移，`k_types[]` 的顺序得跟着改，漏一处就整条类型链错位。
- **易错点**：这类"枚举当数组下标"的写法最怕在中间插新类型；`k_types` 的大小在 `type.h` 里写死成 `[10]`，再加一种类型不改数组大小就越界。另外 `Type::GetTypeSize` 的 switch 里也没有 `VECTOR` 分支，会落到 `throw Exception(UNKNOWN_TYPE)`——不过我在 `src/` 里没搜到任何调用点，所以它目前不构成实际影响，`Column` 那边用的是自己的 `TypeSize()`（VECTOR 返回 `n * sizeof(double)`）。
@@END

@@ENTRY
@@LINE 7250
@@ANCHOR ```cpp
@@EXTRA };
**📖 代码解读**

- **做什么**：`VectorType` 的接口清单，跟 `VarlenType` 基本同构，多了一个把原始字节当 `double` 数组读出来的 `GetVector`。
- **逐行**：
  - `IsInlined(...) { return false; }` —— 定长浮点数组也走 varlen 通道：堆上 `varlen_` + `size_.len_` 记字节数；`Column::IsInlined()` 也把 `VECTOR` 和 `VARCHAR` 一起排除，所以 `VECTOR(3)` 在元组固定区里同样只占 4 字节偏移。
  - `GetVector(val) -> std::vector<double>` —— 它不覆盖基类的虚函数（基类没这个接口），而是 `Value::GetVector()` 用 `reinterpret_cast<VectorType *>` 把单例强转回来再调，所以只有 `TypeId::VECTOR` 的 Value 调它才安全。
  - 8 个 `Compare*` 加 `Min`/`Max` 加 `CastAs` 都在这里声明、在 .cpp 里全是 `UNIMPLEMENTED`——接口留全了但行为没写，正对应"能建表、能存能取、不能比"的现状。
- **易错点**：头文件顶上那句注释说"for varlen_type we always set flag inline as true"，跟本文件 `IsInlined()` 返回 `false` 正好相反，我按代码为准；另外 `GetData` 返回的是 `double[]` 的原始字节而不是 C 字符串，别当 VARCHAR 用。
@@END

@@ENTRY
@@LINE 7274
@@ANCHOR **📖 代码解读**
@@EXTRA    CompareGreaterThan / CompareGreaterThanEquals / Min / Max 同理 */
**📖 代码解读**

- **做什么**：把 `Value` 里的裸指针按 `double[]` 解释，序列化格式完全照抄 VARCHAR 的"4 字节长度 + 内容"。
- **逐行**：
  - `auto size = val.size_.len_ / sizeof(double);` —— `len_` 是**字节数**，维度得除以 8；`VECTOR(3)` 对应 `len_ = 24`，`Column::TypeSize(VECTOR, 3)` 也是这么算的，两边一致。
  - `SerializeTo`：先 `memcpy(storage, &len, 4)` 再拷 `len` 字节数据——和 `VarlenType::SerializeTo` 逐字节相同。这不是巧合：元组尾部解析只认这个格式，共用之后 `DeserializeFrom` 就不用特判长度字段。
  - `DeserializeFrom` 最终走 `Value(type, data, len, manage_data = true)` 那个构造，它会 `new char[len]` 再 memcpy 一份，所以取出来的 `Value` 不引用页上的内存，页被驱逐也不影响。
  - `ToString` 用 `fmt::join` 打成 `[1,1,1]`，`IsNull()` 走 `"vector_null"`、`len == 0` 走空串，这几个分支是照 `VarlenType` 抄的。
- **易错点**：`reinterpret_cast<double *>(val.value_.varlen_)` 假定数据 8 字节对齐，可从元组尾部 `DeserializeFrom` 出来的位置只有 4 字节对齐，x86 上能跑但这是 UB；还有 8 个比较函数全抛 `UNIMPLEMENTED`，所以语句里只要有 `=` / `<` / `ORDER BY` / `GROUP BY` 落到 vector 列上就直接抛异常（不是返回 false）——哈希索引的键比较也走 `Value::CompareLessThan`（`GenericComparator` 逐列 `ToValue`），给 vector 列建哈希索引在比较时同样会抛。
@@END

@@ENTRY
@@LINE 7305
@@ANCHOR **📖 代码解读**
@@EXTRA INSERT INTO t1 VALUES (ARRAY [1.0, 1.0, 1.0], 232), (ARRAY [2.0, 1.0, 1.0], 233), ...;
**📖 代码解读**

- **做什么**：`vector.slt` 的全部内容——建一张带 `VECTOR(3)` 列的表、插三条记录，没有任何查询断言。
- **逐行**：
  - `CREATE TABLE t1(v1 VECTOR(3), v2 integer);` —— `bind_create.cpp:102-109` 的 `if (name == "vector")` 分支把 `typmods` 里的常量当维度：`std::stoi(vector_length_val.ToString())`，再返回 `{colname, TypeId::VECTOR, vector_length}`；不写维度就是那句 "should specify vector length"。
  - `ARRAY [1.0, 1.0, 1.0]` 走的是新增的 `ArrayExpression`（`src/include/execution/expressions/array_expression.h`）：子表达式逐个求值，每个都必须是 `DECIMAL`，否则抛 "vector value can only be constructed from decimal type"，然后 `ValueFactory::GetVectorValue(values)` 拼成 `VECTOR` 值；它自己的输出 schema 是 `Column{"<val>", TypeId::VECTOR, children.size()}`，正好对上列定义里的维度。
  - 两行都是 `statement ok` —— 只断言"执行不报错"，没有 `query` 段比对结果，所以它证明的是建表 + 插入这条链路通，不是查询语义对。
- **易错点**：别把 `vector.slt` 通过当成"向量检索能用"——比较、排序、`CAST` 全是 `UNIMPLEMENTED`，做近邻检索还得另加距离函数和 HNSW / IVF 这类索引；`ARRAY` 的元素必须是浮点字面量（写 `1.0` 而不是 `1`），整数会被那条 DECIMAL 检查挡下来；维度我只顺着 `Column` / `Schema` 这条路读，没找到拿 `Column::GetStorageSize()` 去比对 Value 实际字节数的地方，所以按代码看插 4 维进 `VECTOR(3)` 是查不出来的——这点我没做端到端实验，写保守。
@@END

@@ENTRY
@@LINE 7345
@@ANCHOR **📖 代码解读**
@@EXTRA auto GetTuple(uint32_t index) const -> Tuple { /* 从 HEADER_SIZE 起顺序跳过 index 条记录，再解析 */ }
**📖 代码解读**

- **做什么**：一个只追加、没有槽目录的变长记录页，给外排和哈希连接溢写用。
- **逐行**：
  - `HEADER_SIZE = 8` / `RECORD_HEADER_SIZE = 12` —— 记录头是 `长度(4) + RID 页号(4) + RID 槽号(4)`；带 RID 是为了归并出来的元组还能回溯原表（大结果集只吐 RID 就够）。
  - `if (free_offset_ + needed > BUSTUB_PAGE_SIZE) return false;` —— 不找空洞、不做页内压缩，"放不下就返回 false 让调用方换一页"，简单就在这里。
  - `GetTuple(index)` 从 `HEADER_SIZE` 起一条条跳过 `RECORD_HEADER_SIZE + length` —— 随机访问是 O(index)，所以它只适合游标式的顺序扫描，而外排正是这么用的。
  - 跟 `TablePage` 一比差别就清楚了：没有槽目录（不用 page_id/slot 定位、也没法原地更新）、没有事务与锁语义（`num_tuples_` / `free_offset_` 直接改）、纯追加；所以它拿不到 MVCC 和恢复的任何保护，只能当临时落盘结构。
- **易错点**：正文 §9.6 说它"已实现但无人使用"，这个结论**已经过期**——`src/execution/external_merge_sort_executor.cpp` 现在真的在用：`WriteRun` 把排好序的 buffer 逐页写进去（`Insert` 返回 false 就开新页），`MergeRuns` 用 `MergeSortRun` / `MergeSortRun::Iterator` 按 K 路归并流式读回来，收尾 `DeletePage` 释放，也就是真外排做完之后这块基础设施才接上；另外它保证不了"一条元组一定放得下"，代码里是用 `BUSTUB_ENSURE` 兜的。
@@END

@@ENTRY
@@LINE 7496
@@ANCHOR **📖 代码解读**
@@EXTRA exit=1
**📖 代码解读**

- **做什么**：§10.2 记的 `index-scan-hash.slt` 失败现场，只留了最后几行输出。
- **逐行**：
  - `... （前略，逐条记录行号）` —— sqllogictest 会把每条语句的行号和结果都打出来，这里截掉了前面部分。
  - `SeqScan on not indexed columns` —— 这句不是 SQL 计划，是测试工具里写死的诊断文本（`tools/sqllogictest/sqllogictest.cpp` 的 `ensure:seq_scan` 分支）。触发条件是：工具先 `explain (o)` 拿到**优化后**的计划，发现里面有 `IndexScan`，或者 `"OPTIMIZER"` 之后还留着 `Filter` 节点。
  - `failed to process extra options` —— `ProcessExtraOptions` 返回 false 之后打印的那句，紧接着就 `return 1`，所以 `exit=1`。
- **易错点**：这四行看不出到底踩了哪个条件——`IndexScan` 残留和 `Filter` 没下推会打出**同一句** "SeqScan on not indexed columns"，工具没区分；要定因得自己跑 `bustub-sqllogictest.exe --verbose test\sql\index-scan-hash.slt`，看它打印的 `Extra checks:` 和优化计划（§10.0 的更新表说这条已按"收紧 `OptimizeSeqScanAsIndexScan` 适用条件"修掉）。
@@END

@@ENTRY
@@LINE 7520
@@ANCHOR **📖 代码解读**
@@EXTRA throw Exception(fmt::format("unsupported internal command: {}", sql));
**📖 代码解读**

- **做什么**：shell 内建元命令的派发表，用来解释 `\d __mock_table_1` 为什么报 unsupported。
- **逐行**：
  - `if (sql == "\\dt")` / `if (sql == "\\di")` —— 无参命令用**全等比较**，所以 `\d __mock_table_1` 跟它们都不相等，一路掉到最后一行。
  - `StringUtil::StartsWith(sql, "\\dbgmvcc")` / `"\\txn"` —— 要带参数的命令改用前缀匹配再 `Split` 出参数，两种写法在这个 switch 里混着用。
  - `throw Exception(fmt::format("unsupported internal command: {}", sql));` 是兜底分支，它抛在**元命令派发**阶段，跟 Binder、QueryExecutor 都没关系。
- **易错点**：这段是**快照**、已经过期——我读当前代码时 `\d ` 已经补上了（`if (StringUtil::StartsWith(sql, "\\d "))` 调 `CmdDisplayTable`，注释里还特意写了"要放在 `\dt` / `\di` 之后判断，避免抢走这些命令"），另外还多了 `\stats [table]`，所以 `subquery.slt` 那条失败现在应该已经不成立；正文说这是"上游错配"是对的，【照】那边同样没有这个命令，不是【主】引入的回归。
@@END

@@ENTRY
@@LINE 7604
@@ANCHOR **📖 代码解读**
@@EXTRA [  FAILED  ] DiskManagerTest.ReadWriteLogTest (0 ms)
**📖 代码解读**

- **做什么**：§10.4 的失败现场——写日志再读回来，`memcmp` 不一致。
- **逐行**：
  - `[ RUN      ] DiskManagerTest.ReadWriteLogTest` —— gtest 的用例开始标记，说明这个用例**真的跑了**（没被 `DISABLED_` 跳过），和 §10.3 里那批"0 tests ran"的性质完全不同。
  - `std::memcmp(buf, data, sizeof(buf))` 期望 `0`、实际 `-1` —— `memcmp` 的返回值是"第一个不同字节的差"，`-1` 只说明 `buf` 那个字节更小，既不说明长度不对，也不说明整段都错。
  - `(0 ms)` —— 瞬间失败，可以排除超时、并发抖动这类解释。
- **易错点**：`memcmp` 的返回值不是布尔，别按 0/1 读；同一文件另外三个用例（`ReadWritePageTest` / `DeletePageTest` / `ThrowBadFileTest`）是过的，范围能收窄到**日志文件**的读写偏移或刷盘时机，而不是 DiskManager 整体；还有 §10.0 的更新表把这条标成"已修（`ReadLog` 的 `seekp`→`seekg`、先 `clear()`、用 `gcount()==0` 判空）"，所以这段是修复前的快照，别照着它去改代码。
@@END

@@ENTRY
@@LINE 7759
@@ANCHOR ---
@@EXTRA    依赖：P1 的 DiskManager、P4 的事务状态与 LSN
**📖 代码解读**

- **做什么**：一张 P0 → P4 的依赖图，用来判断"改一个模块会波及谁"。
- **逐行**：
  - `P0 Primer` 单独一块——只练 C++（模板 / 智能指针 / 并发容器），不参与主链路，所以它出问题不影响别的 Lab。
  - `P1` 那串 `DiskManager → DiskScheduler → BufferPoolManager → PageGuard` 是单向下沉；`Replacer` 挂在 `BufferPoolManager` 这一层（只被 BPM 调用），所以替换器接口能不能用取决于 BPM 怎么取页。
  - `P2` 把产出写成四个具体的东西（IndexScan / NestedIndexJoin / OrderByAsIndexScan / SeqScanAsIndexScan），这四个正好是 P3 优化器规则的输入。
  - `P3` 的写路径依赖 P4 的 MVCC 接口（undo log + 时间戳），所以 `p3.02/03/04` 能过反过来证明 P4 的写路径是通的；`Recovery` 依赖 P1 的 DiskManager 和 P4 的 LSN，这也是 `LogRecovery` 没实现也不影响前四个 Lab 跑测试的原因。
- **易错点**：这张图把"编译期依赖"和"运行期调用"混着画了；实际源码里 `lock_manager.cpp` / `checkpoint_manager.cpp` 一度根本没进 CMakeLists（第 8 章 8.8.4、§10.5 ①′），所以图上 P4 的"2PL 锁"那一支在旧构建里是**不存在**的；看这张图要和当天的构建清单对一遍，别把图上的模块都当成一定在跑。
@@END
