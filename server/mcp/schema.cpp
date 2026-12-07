// schema.cpp — MCP 工具的 JSON Schema 定义（对外工具清单的唯一事实源）
#include "schema.h"

#include <iostream>

namespace gg {

static json_t prop(const std::string &type, const std::string &desc,
                   const std::string &extra = "") {
    json_t p{{"type", type}, {"description", desc}};
    if (!extra.empty()) {
        // extra 形如 "\"enum\":[\"a\",\"b\"]" 的 JSON 片段, 合并进属性
        try {
            json_t e = json_t::parse("{" + extra + "}");
            for (auto it = e.begin(); it != e.end(); ++it) p[it.key()] = it.value();
        } catch (...) {
            /* extra 是开发期硬编码的 JSON 片段，解析失败说明这里写错了。
             * 静默忽略会让 schema 丢掉 enum 之类的约束，AI 调用时看不出可选值，
             * 而且没有任何迹象 —— 开发期的笔误必须当场喊出来。 */
            std::cerr << "[schema] bad extra json (ignored): " << extra << "\n";
        }
    }
    return p;
}

static tool_def_t tool(const std::string &name, const std::string &desc, json_t props,
                       json_t required) {
    tool_def_t t;
    t.name = name;
    t.description = desc;
    t.input_schema = {{"type", "object"}, {"properties", props}, {"required", required}};
    return t;
}

static const std::vector<tool_def_t> &build() {
    static std::vector<tool_def_t> defs = {
        // ---- 进程管理 ----
        tool("memko_list_processes", "列出设备上所有进程（pid/名称/comm/uid），支持按名称过滤",
             json_t{{"filter", prop("string", "可选过滤关键字（匹配 name 或 comm）")}},
             json_t::array()),
        tool("memko_attach",
             "附加目标进程（pid 或包名/进程名），初始化内核通道与搜索会话；32 位进程不支持",
             json_t{
                 {"pid", prop("integer", "进程 pid（与 name 二选一）")},
                 {"name", prop("string", "进程名或包名（与 pid 二选一）")},
             },
             json_t::array()),
        tool("memko_detach", "分离当前目标进程，停止冻结并清空结果", json_t::object(),
             json_t::array()),
        tool("memko_target_info", "目标进程内存映射概况 + 模块列表（区域/权限/基址）",
             json_t::object(), json_t::array()),
        tool("memko_module_list", "目标进程已加载模块列表（路径+基址+大小）", json_t::object(),
             json_t::array()),

        // ---- 内存搜索 ----
        tool("memko_search",
             "已知值精确搜索。value 支持十进制/0x十六进制，float/double 支持小数；"
             "type=bytes 时 value 为 hex 字节序列（AoB 特征码，如 \"48 65 4C 4C\"）。"
             "字符串搜索：传 encoding（utf-8/utf-16）+ type=bytes，value 为原始文本"
             "（玩家名/道具名），设备端转字节扫描 —— 搜完整词默认带终止符，"
             "substring=true 搜子串。"
             "组合搜索：value=\"v1;v2;v3::span\"（如 \"100;80;30::32\"），找一组"
             "顺序无关地挤在 span 字节内的值（血量/护盾/弹药并排摆放的招牌场景）；"
             "结果集存第一个值的地址，refine 照常收缩。span 缺省 256、上限 4096。"
             "响应总是带 degraded：true 表示有工作线程失败，count 只代表实际扫过的"
             "那部分（结果不完整），此时另附 worker_fail（失败线程数）—— "
             "不要把 count 当完整结果，要完整覆盖得重搜或缩小 region/module",
             json_t{
                 {"value", prop("string", "要搜索的值（如 \"100\"、\"0x64\"、\"3.14\"；type=bytes "
                                          "时为 hex 序列如 \"48 65 4C 4C\"）")},
                 {"type", prop("string", "值类型",
                               "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\","
                               "\"double\",\"bytes\"]")},
                 {"region",
                  prop("string",
                       "搜索区域。默认：给了 module 就扫该模块全部可读段（含代码段 r-xp），"
                       "没给 module 就只扫匿名可写段（堆/栈）。"
                       "特征码搜索必须走 module 或 region=all —— 匿名段里没有 .so 的代码段",
                       "\"enum\":[\"anonymous\",\"writable\",\"all\"]")},
                 {"module",
                  prop("string", "限定模块范围（可选，子串匹配 maps 路径，如 \"libil2cpp.so\"）。"
                                 "给了就只搜该模块的映射段 —— 特征码/静态数据搜索必用，"
                                 "整片堆一起扫噪声巨大。注意匿名段不含任何模块名")},
                 {"encoding", prop("string", "字符串搜索编码（utf-8 / utf-16），value 为原始文本",
                                   "\"enum\":[\"utf-8\",\"utf-16\"]")},
                 {"substring",
                  prop("boolean",
                       "true=搜子串（不带终止符）。默认 false=完整匹配（带 NUL 终止符）")},
             },
             json_t{"value"}),
        tool("memko_search_unknown_init",
             "模糊搜索初始化：未知初值，建立候选位图+快照（内存上限 256MB）。"
             "响应含 skipped_bytes/warning 时表示有内存没纳入扫描"
             "（此时\"搜不到\"可能只是\"没扫\"，想覆盖可以换 region 或用精确搜索）。"
             "注意：目标处于活跃状态（游戏在跑、数值持续变化）时，后续 refine 会把"
             "期间所有变化都算进去，难以收敛；建议在数值稳定的时刻（菜单/暂停/操作间隙）"
             "初始化，再让目标发生一次明确变化后 refine",
             json_t{
                 {"type",
                  prop("string", "元素类型（模糊粒度）",
                       "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\",\"double\"]")},
                 {"region",
                  prop("string",
                       "搜索区域。默认：给了 module 就扫该模块全部可读段（含代码段 r-xp），"
                       "没给 module 就只扫匿名可写段（堆/栈）。"
                       "特征码搜索必须走 module 或 region=all —— 匿名段里没有 .so 的代码段",
                       "\"enum\":[\"anonymous\",\"writable\",\"all\"]")},
                 {"module",
                  prop("string", "限定模块范围（可选，子串匹配 maps 路径，如 \"libil2cpp.so\"）。"
                                 "给了就只搜该模块的映射段 —— 特征码/静态数据搜索必用，"
                                 "整片堆一起扫噪声巨大。注意匿名段不含任何模块名")},
             },
             json_t::array()),
        tool("memko_search_refine",
             "细化候选：按「当前值 vs 基线」的比较结果收缩。模糊搜索（unknown_init）与"
             "精确/区间搜索共用本命令；op=undo 回退上一步（最多 3 步）。"
             "⚠ 区间/AoB 搜索后的**首次 refine 只建立基线（候选数不变，op 被忽略），第二次起才按 "
             "op 收缩**"
             "——这是设计而非 bug：区间候选值各不相同，第一轮必须先读回真实值。"
             "精确搜索（搜已知值）搜索即基线，无此限制。"
             "增量比较：op=increased_by/decreased_by + by=N 只留变化量恰好为 N 的候选"
             "（\"扣了 25 血\"场景，比 decreased 再人肉看差值省一整轮）",
             json_t{
                 {"op", prop("string", "细化操作",
                             "\"enum\":[\"increased\",\"decreased\",\"unchanged\",\"changed\","
                             "\"increased_by\",\"decreased_by\",\"undo\"]")},
                 {"by", prop("number", "增量比较的目标变化量（op=*_by 时必传，>0）")},
             },
             json_t{"op"}),
        tool("memko_search_undo",
             "撤销最近一步细化：恢复上一步的候选集（最多回退 3 步）。"
             "模糊搜索恢复位图，精确/区间搜索恢复地址数组",
             json_t::object(), json_t::array()),
        tool("memko_filter_results",
             "在现有结果集上按**当前值**过滤，原地砍掉不符合的条目（可 memko_search_undo 回退）。"
             "搜索出上万条候选时先用它收窄，再去 get_results —— 否则只能分页看上百万条。"
             "min/max 可选（只给一边也行），exclude_nan 只对 float/double 有意义，nonzero 排掉 0。"
             "至少给一个条件",
             json_t{
                 {"min", prop("number", "保留 >= min 的条目（可选）")},
                 {"max", prop("number", "保留 <= max 的条目（可选）")},
                 {"exclude_nan", prop("boolean", "排除 NaN/Inf（仅 float/double）")},
                 {"nonzero", prop("boolean", "排除值为 0 的条目")},
             },
             json_t::array()),
        tool("memko_screen_diff",
             "屏幕区域差分：判断指定矩形区域**画面有没有变化**（不读数字，不做 OCR）。"
             "第一次调用建立基线返回 baseline=true；之后每次与上一次比较。"
             "基线只保留最近使用的 32 个区域（LRU）：被淘汰的区域下次调用会重建基线"
             "（返回 baseline=true，只损失一次比较，不报错）。"
             "用法：数值变化前后各调一次，changed=true 说明该区域确实变了，再去 refine 搜索。"
             "为什么不用它读数：OCR 认错一个数字会让整轮搜索报废，精确值一律走 memko_read。"
             "延迟约 200ms（设备端 raw 截图 + 只回传 ROI 灰度）",
             json_t{
                 {"x", prop("integer", "左上角 X（px）")},
                 {"y", prop("integer", "左上角 Y（px）")},
                 {"w", prop("integer", "区域宽（px）")},
                 {"h", prop("integer", "区域高（px）")},
                 {"scale",
                  prop("integer", "降采样倍数（默认 4，越大越快越粗；ROI 过大时设备会自动上调）")},
                 {"threshold", prop("integer", "单像素差值阈值（默认 16，抗抗锯齿/闪烁噪声）")},
                 {"min_ratio", prop("number", "变化像素占比阈值（默认 0.02 即 2%）")},
                 {"reset", prop("boolean", "true=丢弃旧基线重建（换了页面/分辨率后用）")},
             },
             json_t{"x", "y", "w", "h"}),
        tool("memko_screen_watch_refine",
             "等画面变化并自动 refine：轮询指定区域，一旦检测到变化就对当前结果集做一次 refine。"
             "替代「截图→比对→再截图→refine」的两三轮往返，一次调用完成。"
             "阻塞到触发或超时（timeout_ms 上限 10s；阻塞期间其他工具调用会排队，"
             "要等更久请改用 memko_screen_diff 轮询）。"
             "典型用法：搜出一批候选 → 调它 → 在游戏里点一下买东西 → 它返回 triggered=true 和 "
             "remaining",
             json_t{
                 {"x", prop("integer", "左上角 X（px）")},
                 {"y", prop("integer", "左上角 Y（px）")},
                 {"w", prop("integer", "区域宽（px）")},
                 {"h", prop("integer", "区域高（px）")},
                 {"op", prop("string", "触发后的 refine 操作",
                             "\"enum\":[\"increased\",\"decreased\",\"unchanged\",\"changed\"]")},
                 {"timeout_ms", prop("integer", "最长等待（默认 5000，上限 10000）")},
                 {"poll_ms",
                  prop("integer", "轮询间隔（默认 250；截图本身约 150ms，再小没有意义）")},
                 {"settle_ms",
                  prop("number",
                       "检测到变化后等多久再 refine（默认 100，防数字滚动动画取到中间值）")},
                 {"scale", prop("integer", "降采样倍数（默认 4，ROI 大时设备会自动上调）")},
                 {"threshold", prop("integer", "单像素差值阈值（默认 16）")},
                 {"min_ratio", prop("number", "判定为变化的最小像素占比（默认 0.02）")},
                 {"reset", prop("boolean", "true=丢弃旧基线重新开始（换了页面后用）")},
             },
             json_t{"x", "y", "w", "h"}),
        tool("memko_search_range",
             "区间搜索：min <= 值 <= max（按类型解释）。找指针/地址类目标的主力工具。"
             "注意：区间搜索后**首次 memko_search_refine 只建立基线（候选数不变），第二次起才按 op "
             "收缩**"
             "—— 区间候选值各不相同，无法像精确搜索那样拿单一值当基线。"
             "aligned=false 可扫非对齐位置（查 packed 结构才需要，默认只扫自然对齐）。"
             "响应总是带 degraded：true 表示有工作线程失败，count 只代表实际扫过的"
             "那部分（结果不完整），此时另附 worker_fail（失败线程数）—— "
             "不要把 count 当完整结果，要完整覆盖得重搜或缩小 region/module",
             json_t{
                 {"min", prop("number", "区间最小值")},
                 {"max", prop("number", "区间最大值")},
                 {"type",
                  prop("string", "值类型",
                       "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\",\"double\"]")},
                 {"region",
                  prop("string",
                       "搜索区域。默认：给了 module 就扫该模块全部可读段（含代码段 r-xp），"
                       "没给 module 就只扫匿名可写段（堆/栈）。"
                       "特征码搜索必须走 module 或 region=all —— 匿名段里没有 .so 的代码段",
                       "\"enum\":[\"anonymous\",\"writable\",\"all\"]")},
                 {"module",
                  prop("string", "限定模块范围（可选，子串匹配 maps 路径，如 \"libil2cpp.so\"）。"
                                 "给了就只搜该模块的映射段 —— 特征码/静态数据搜索必用，"
                                 "整片堆一起扫噪声巨大。注意匿名段不含任何模块名")},
                 {"aligned", prop("boolean", "只扫自然对齐位置（默认 true）")},
             },
             json_t{"min", "max"}),
        tool("memko_result_count",
             "当前搜索结果数量（含模糊候选数）。summary=true 时附值分布 top-8："
             "候选上万条时先看这个 —— 如果绝大多数条目的值相同，说明搜索条件太宽，"
             "真正的目标在剩下那几百条里，接着用 memko_filter_results 收窄。"
             "返回的 type 是**结果集自身的值类型**（模糊态未物化时可能缺失）："
             "get_results 的 value 是原始位模式的十进制串，float/double 要按这个类型"
             "回读真值，否则看到的是位模式整数",
             json_t{
                 {"summary",
                  prop("boolean", "附带值分布 top-8（要读一遍全量候选，约 20ms/3 万条）")},
             },
             json_t::array()),
        tool("memko_get_results",
             "分页获取搜索结果（地址+"
             "当前值），结果在设备端维护；值的类型自动取搜索结果集自身类型，无需传 type",
             json_t{
                 {"offset", prop("integer", "起始下标（默认 0）")},
                 {"limit", prop("integer", "返回条数（默认 100，上限 10000）")},
             },
             json_t::array()),
        tool("memko_clear_results", "清空当前搜索结果（含模糊状态）", json_t::object(),
             json_t::array()),
        tool("memko_results_save",
             "把当前结果集（地址+最近值）存到设备 /data/adb/memko/results/<name>.json。"
             "agentd 重启/断线后结果集全丢，长任务保存后可用 memko_results_load 跨会话恢复；"
             "模糊搜索会先物化成地址再存。name 限 [A-Za-z0-9._-]{1,64}",
             json_t{{"name", prop("string", "保存名（不含路径，限 [A-Za-z0-9._-]{1,64}）")}},
             json_t{"name"}),
        tool("memko_results_load",
             "从设备恢复之前用 memko_results_save 存的结果集（跨会话）。"
             "恢复成精确结果集：类型与保存值作为 refine 基线，"
             "increased_by/decreased_by 等 op 可继续用",
             json_t{{"name", prop("string", "保存名")}}, json_t{"name"}),
        tool("memko_results_refresh",
             "手动刷新结果集现值并重置 refine 基线：重读全部候选的当前值，"
             "返回 changed（与上次快照不同的条数）/ dropped（读不到被剔除的）/ count。"
             "之后的 refine（increased/decreased 等）从刷新时刻重新起算 —— "
             "搜索后游戏里值已变了几轮时，先 refresh 再 refine 才不会拿老基线比较。"
             "区间/AoB/模糊物化后没有基线的场景，refresh 直接建基线（changed=0）。"
             "只读操作，不筛选，可 gg_undo 回退",
             json_t::object(), json_t::array()),
        tool("memko_region_dump",
             "内存区域快照备份（CE Memory dump）：把 [addr, addr+len) 整块读到设备"
             " /data/adb/memko/dumps/<name>.bin（带原址/长度/FNV 校验和头部）。"
             "改数值/做实验前先 dump 一份，改坏了用 memko_region_restore 一键写回。\n"
             "残缺即失败：区间里有读不了的页（已回收）会直接报错并删除不完整备份，"
             "不会补 0 —— 补零备份恢复时会把假数据写回目标进程。\n"
             "上限 64MB；name 限 [A-Za-z0-9._-]{1,64}",
             json_t{
                 {"name", prop("string", "备份名（不含路径，限 [A-Za-z0-9._-]{1,64}）")},
                 {"addr", prop("string", "起始地址（0x 十六进制）")},
                 {"len", prop("integer", "字节数（1..67108864）")},
             },
             json_t{"name", "addr", "len"}),
        tool("memko_region_restore",
             "把 memko_region_dump 存的区域快照写回内存。缺省写回 dump 时的原址；"
             "显式给 addr 可写到别处（把备份对照到另一块内存）。\n"
             "写回前先完整校验 FNV：文件在设备上损坏（重启/写穿/手工编辑）会拒绝写回，"
             "把坏数据灌进目标进程比不恢复更危险。\n"
             "来源进程校验：dump 头里记了来源进程名，与当前 attach 的目标不同则拒绝写回"
             "（拿 A 游戏的备份写进 B 进程，长度与校验和全都合法，只能靠进程名拦）。"
             "确认要跨进程写才传 force=true；v1 旧备份没有进程名，按旧行为放行。\n"
             "写操作，safe_mode 下被拒绝",
             json_t{
                 {"name", prop("string", "备份名")},
                 {"addr", prop("string", "写回起始地址（可选，缺省 = dump 原址）")},
                 {"force", prop("boolean", "备份来自别的进程也照写（默认 false = 拒绝）")},
             },
             json_t{"name"}),
        tool("memko_dump_list",
             "列出设备上已有的内存快照备份（memko_region_dump 存的所有文件）："
             "返回每个备份的 name / 原址 orig_addr / 字节数 / FNV 校验和。"
             "跨会话后不知道设备上有什么备份时先调这个，再 memko_region_restore",
             json_t::object(), json_t::array()),
        tool("memko_region_diff",
             "比较内存区域的两份内容，报差异区间（CE compare memory）。"
             "省略 other：dump 备份 vs 目标进程当前内存 —— 看备份到现在被改成什么样、"
             "或验证 restore 是否真写回；给 other：两个 dump 互比（要求同一区域，"
             "原址与长度一致）。返回 {regions,diff_bytes,diffs:[{addr,span,a,b}]}，"
             "a/b 是区间起点最多 16 字节的 hex。相邻差异间隔 ≤ gap 字节会合并成一个区间，"
             "跨度 span 可能含中间未变字节；diff_bytes 是精确差异字节数",
             json_t{
                 {"name", prop("string", "备份名（memko_region_dump 时用的 name）")},
                 {"other", prop("string", "另一份备份名（可选；省略 = 对比当前内存）")},
                 {"gap", prop("integer", "差异合并阈值字节数（0..64，默认 4）")},
                 {"limit", prop("integer", "最多报告多少个区间（1..5000，默认 500）")},
             },
             json_t{"name"}),

        // ---- 读写修改 ----
        tool("memko_read", "读取指定地址的值（按类型解释）",
             json_t{
                 {"addr", prop("string", "目标地址（0x 十六进制）")},
                 {"type",
                  prop("string", "值类型",
                       "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\",\"double\"]")},
             },
             json_t{"addr"}),
        tool("memko_read_bytes",
             "读取指定地址的原始字节（hex）。save_to 指定时为落盘模式："
             "server 自动分段读取（每段 256KB），原始二进制写入 export_dir 下的文件，"
             "返回 {saved,size,read_ok,segments,complete}，不占对话带宽（适合大段 dump）。"
             "读取失败的区间会被补 0 保长度对齐，此时 complete=false 并给出 missing "
             "区间，不得当作完整数据使用",
             json_t{
                 {"addr", prop("string", "目标地址")},
                 {"len", prop("integer", "字节数（默认 64；hex 模式上限 65536，save_to "
                                         "模式自动分段，受 max_save_bytes 约束）")},
                 {"save_to", prop("string", "落盘相对路径（可选）：只能写到配置的 export_dir "
                                            "内，拒绝绝对路径、盘符与 `..`；不再返回 hex")},
             },
             json_t{"addr"}),
        tool("memko_hex_dump",
             "读取指定地址的字节并以 hex 转储（同 memko_read_bytes，含 save_to 落盘模式）",
             json_t{
                 {"addr", prop("string", "目标地址")},
                 {"len", prop("integer", "字节数（默认 64；hex 模式上限 65536，save_to "
                                         "模式自动分段，受 max_save_bytes 约束）")},
                 {"save_to", prop("string", "落盘相对路径（可选）：只能写到配置的 export_dir "
                                            "内，拒绝绝对路径、盘符与 `..`；不再返回 hex")},
             },
             json_t{"addr"}),
        tool("memko_view_memory",
             "结构化查看内存：把 addr 起的一段内存按 element_type 自动解析为元素列表，"
             "AI 据此理解结构体布局。int32/float32 输出数值+原始位；pointer（arm64 8 字节）"
             "额外标注目标地址是否映射及所在模块，可继续用 memko_read / memko_view_memory "
             "跟随指针。",
             json_t{
                 {"addr", prop("string", "起始地址（十六进制 0x...）")},
                 {"range",
                  prop("integer", "元素个数（按 element_type 宽度逐个解析；默认 8，上限 512）")},
                 {"element_type",
                  prop("string", "元素解释类型", "\"enum\":[\"int32\",\"float32\",\"pointer\"]")},
             },
             json_t{"addr"}),
        tool("memko_write", "写入指定地址（整型支持 0x 前缀；float/double 支持小数）",
             json_t{
                 {"addr", prop("string", "目标地址")},
                 {"value", prop("string", "要写入的值")},
                 {"type",
                  prop("string", "值类型",
                       "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\",\"double\"]")},
             },
             json_t{"addr", "value"}),
        tool(
            "memko_set_results",
            "批量修改搜索结果。两种模式：①values=[{index|addr, value}] 逐条改；"
            "②all=true + value 把整个结果集改成同一值（在设备端遍历，不占对话带宽）。"
            "type 省略时用结果集自身类型。all 模式可带 offset/limit 只改结果集的"
            "一段（从第 offset 条起算 limit 条），翻页后批量改就不会改到头部",
            json_t{
                {"values", prop("array", "批量条目：[{\"index\":0,\"value\":\"99999\"}] 或 "
                                         "[{\"addr\":\"0x...\",\"value\":\"...\"}]")},
                {"value", prop("string", "all=true 时的目标值（全部结果改成它）")},
                {"all", prop("boolean", "true=整个结果集改成 value（与 values 二选一）")},
                {"offset", prop("integer",
                                "仅 all=true：从结果集第 offset 条开始（默认 0）；与 values 互斥")},
                {"limit",
                 prop("integer", "仅 all=true：最多改多少条（默认到末尾，从 offset 起算）")},
                {"type",
                 prop("string", "值类型",
                      "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\",\"double\"]")},
            },
            json_t::array()),
        tool("memko_freeze", "冻结地址：后台循环持续写入锁定值（detach 自动清理）",
             json_t{
                 {"addr", prop("string", "目标地址")},
                 {"value", prop("string", "锁定值")},
                 {"type",
                  prop("string", "值类型",
                       "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\",\"double\"]")},
             },
             json_t{"addr", "value"}),
        tool("memko_unfreeze", "解冻：不带 addr 则全部解冻",
             json_t{
                 {"addr", prop("string", "可选：解冻指定地址")},
             },
             json_t::array()),
        tool("memko_freeze_results",
             "批量冻结当前结果集（一次请求，设备端遍历）。不带 value 时按每条地址的"
             "**当前值**冻结（锁住现状），带 value 则全部冻结成该值。"
             "冻结表容量 256：超出部分不冻结并回报 truncated，需要先用更严的 refine 收窄候选。"
             "读不到当前值的条目会被跳过并计入 skipped，不会被当成 0 冻上。"
             "翻页后批量冻结必须带 offset（从第 offset 条起算 limit 条），否则冻的是头部 N 条",
             json_t{
                 {"value", prop("string", "可选：统一冻结成该值；省略则锁住每条当前值")},
                 {"type",
                  prop("string", "值类型（省略用结果集自身类型）",
                       "\"enum\":[\"byte\",\"word\",\"dword\",\"qword\",\"float\",\"double\"]")},
                 {"offset", prop("integer", "从结果集第 offset 条开始（默认 0；越界报错）")},
                 {"limit",
                  prop("integer", "最多处理多少条（默认全部，从 offset 起算，受 256 槽位限制）")},
             },
             json_t::array()),
        tool("memko_freeze_save",
             "把当前冻结表（地址/大小/值/active 状态）存到设备"
             " /data/adb/memko/freezes/<name>.json。agentd 重启/断线后冻结表全丢"
             "（挂机锁血会静默失效），保存后可用 memko_freeze_load 一键恢复",
             json_t{{"name", prop("string", "保存名（不含路径，限 [A-Za-z0-9._-]{1,64}）")}},
             json_t{"name"}),
        tool("memko_freeze_load",
             "恢复之前用 memko_freeze_save 存的冻结表（全或无：任一条目非法则原表不动）。"
             "恢复的是锁定值与 active 状态，循环线程下一轮起继续写回。"
             "需先 attach 目标进程 —— 冻结地址只对原目标进程有意义",
             json_t{{"name", prop("string", "保存名")}}, json_t{"name"}),

        // ---- 分析定位 ----
        tool("memko_module_base", "按名称找模块基址（子串匹配）",
             json_t{
                 {"name", prop("string", "模块名关键字，如 \"libil2cpp.so\"")},
             },
             json_t{"name"}),
        tool("memko_calc_offset", "计算地址相对模块基址的偏移",
             json_t{
                 {"addr", prop("string", "目标地址")},
                 {"module", prop("string", "模块名关键字（缺省返回原地址）")},
             },
             json_t{"addr"}),
        tool("memko_aob_resolve",
             "签名 → 全局变量地址：一条命令走完 \"AoB 扫特征码 + 反汇编命中点附近 + "
             "解 ARM64 的 ADRP+ADD/LDR + 读目标值\"。"
             "典型用途：社区工具里的 GNames / GUObjectArray 之类全局指针，"
             "原本要手工来回 5 轮（扫描→读代码→看反汇编→心算地址→验证），"
             "现在一次拿到命中地址、指令证据和目标地址。",
             json_t{
                 {"pattern",
                  prop("string", "特征码（hex，支持通配）：e1 ?? 40 b9 e2 ?? 40 b9 e3 ?? 40 39。"
                                 "?? 整字节通配，?B 只比低半字节，8? 只比高半字节")},
                 {"back", prop("integer", "命中点往前读多少字节再做反汇编（默认 32，上限 256）。"
                                          "ADRP 一般在命中点之前几条指令")},
                 {"count", prop("integer", "最多处理几个命中（默认 8，上限 32）")},
                 {"deref", prop("boolean", "是否读取目标地址处的值（默认 true）。ADRP+LDR 那种，"
                                           "target 是存放指针的槽位，value 才是全局变量本身")},
             },
             json_t{"pattern"}),
        tool("memko_pointer_scan",
             "指针扫描：在可写区找指向当前搜索结果地址的指针（dword/qword）。"
             "lookback 用于\"指针指向对象首址、目标字段在对象内部\"的情况"
             "（C++ 对象普遍如此）——精确匹配在这种情况下必然搜不到，"
             "因为持有者存的是对象首址而不是成员地址。",
             json_t{
                 {"type", prop("string", "指针宽度", "\"enum\":[\"dword\",\"qword\"]")},
                 {"cap", prop("integer", "输出上限（默认 5000）")},
                 {"addr", prop("string",
                               "单目标模式：只扫指向这个地址的指针（十六进制 0x...）。"
                               "不传则把当前结果集的每个地址都当目标 —— 结果集有几千条时"
                               "lookback 会被严重稀释，想验证\"到底有没有指针指向它\"必须用这个")},
                 {"lookback",
                  prop("integer", "回看范围（默认 0=精确匹配，上限 0x100000）。命中条件放宽为 "
                                  "[目标-lookback, 目标+lookback]，一次抓出所有指向该对象的指针。"
                                  "对象大小 0x200 以内给 0x200 就够")},
                 {"aligned",
                  prop("boolean", "只扫自然对齐位置（默认 true）。ARM64 指针天然按 8 字节对齐，"
                                  "非对齐命中基本都是二进制数据里的巧合")},
             },
             json_t::array()),
        tool("memko_pointer_chain",
             "多级指针追踪：从 addr（指针容器）开始逐级解引用 8 字节指针，"
             "每级标注目标映射/模块/模块内偏移/是否落在区域起点（基址），"
             "直到空指针、未映射、环或达到 max_depth。配合 memko_pointer_scan 使用："
             "先找指向目标值的容器，再沿链追到基址，还原 base+offset 结构。",
             json_t{
                 {"addr", prop("string", "起始地址（此处存有 8 字节指针；十六进制 0x...）")},
                 {"max_depth", prop("integer", "最大追踪深度（默认 8，上限 32）")},
             },
             json_t{"addr"}),
        tool("memko_pointer_path",
             "多级指针链**反向搜索**（CE pointer scan）：给一个目标地址，自动回溯出"
             "「模块锚点 → … → 目标」的完整链，每级给出指针位置、指针值、偏移，"
             "以及锚点所在模块与模块内偏移。\n"
             "与 memko_pointer_scan 互补：那个只找**一级**（谁指向它），拿到容器地址后还得"
             "人肉继续追；这个一次跑完 N 级并直接落到模块（基址每次启动稳定，链才可复用）。"
             "memko_pointer_chain 则是反方向——按你给定的地址逐级解引用，用来**验证**一条已知链。\n"
             "典型用法：搜索结果收敛到 1~3 个地址后，对其中之一跑 pointer_path，"
             "拿到 base+offset 的稳定表达（换存档/重开游戏后仍可用）。\n"
             "注意：**每级都要把可写区完整扫一遍**（与 memko_pointer_scan 同量级耗时，"
             "微信量级进程单级约 10s），所以 depth 别一上来给 4；先用 depth=2 试通再加。",
             json_t{
                 {"addr",
                  prop("string", "目标地址（十六进制 0x...），通常是结果集里收敛下来的那个")},
                 {"type", prop("string", "指针宽度", "\"enum\":[\"dword\",\"qword\"]")},
                 {"depth",
                  prop("integer", "最大回溯级数 1..6（默认 3）。每级一次全内存扫描，级数越大越慢")},
                 {"lookback",
                  prop("integer",
                       "每级容差（默认 4096 = 0x1000）。链上每级几乎都是「对象首址 + 成员偏移」，"
                       "精确匹配必然断链；上限 0x10000，再大会把整片堆吸进来变成噪声")},
                 {"module",
                  prop("string", "只把锚点限制在该模块内（子串匹配，如 \"libil2cpp.so\"）。"
                                 "目标进程映射了大量 .so 时用它把链收敛到关心的那个")},
                 {"cap", prop("integer", "返回链数上限 1..2000（默认 200）")},
             },
             json_t{"addr"}),
        tool("memko_resolve_symbol",
             "地址静态解析：解析目标地址所属模块 / 模块加载基址 / 模块内偏移，"
             "并在 ELF .dynsym 中查找最近的导出符号，得到函数名（纯本地解析，不依赖外部工具）。",
             json_t{
                 {"addr", prop("string", "目标地址（十六进制 0x...）")},
             },
             json_t{"addr"}),
        tool("memko_pause", "暂停目标进程（SIGSTOP）", json_t::object(), json_t::array()),
        tool("memko_resume", "恢复目标进程（SIGCONT）", json_t::object(), json_t::array()),

        // ---- 内核与 GG 核心加载 ----
        tool("memko_self_test",
             "驱动通道自检：打开自身进程句柄并回环读两个静态变量，确认内核通道真的能用。"
             "不要求 attach，适合会话开始或 memko_kernel_status 报 unavailable 时先跑一次。"
             "判据看 state/state_str，不要只看 reads —— 本机内核上「读自身进程」可能返回成功"
             "但内容全 0（驱动对 self 路径的缺陷），跨进程读写不受影响；那种情况 state 仍是 "
             "kernel-driver，warn 字段会说明。",
             json_t::object(), json_t::array()),
        tool("memko_kernel_status",
             "内核驱动通道状态：kernel-driver / 降级层 / 自检 / 统计。"
             "op=\"reconnect\" 触发驱动热重连：KO 重载/回滚后不重启 agentd 用它恢复通道；"
             "失败会返回明确错误，不会静默降级。不传 op 只读状态",
             json_t{
                 {"op", prop("string", "reconnect=驱动热重连（可选）", "\"enum\":[\"reconnect\"]")},
             },
             json_t::array()),

        // ---- 硬件断点监视（CE 式"什么访问了这个地址"） ----
        tool(
            "memko_watch_set",
            "对目标进程某地址设置硬件写监视点（brk-driver hwbp 模块，CE "
            "式「什么访问了这个地址」）。"
            "设置成功后可监视目标代码对该地址的访问，用 memko_watch_poll 取命中（含 pc 与寄存器），"
            "据此定位写者指令 → 反查权威变量。\n"
            "**可同时挂多个断点**：重复调用本工具即可，每次挂一个不同地址；"
            "同一地址重复调用会覆盖原断点。上限 8 个（ARM64 硬件槽位有限）。"
            "返回值 breakpoints 数组列出当前所有断点。\n"
            "依赖自编译的 brk-driver 模块（scripts/build_ko.sh all 产出，"
            "由 deploy.ps1 自动部署）。agentd 首次调用时会探测模块命令码基准："
            "上游 afei 那份 prebuilt 是 0 起始枚举且回调用 mutex，发 INST 会打崩内核，"
            "探测不通过则返回 DEGRADED 并说明原因。",
            json_t{
                {"addr", prop("string", "要监视的地址（十六进制 0x...）")},
                {"type", prop("integer", "断点类型：1=读 2=写(默认) 3=读写 4=执行")},
                {"len", prop("integer", "监视长度（默认 4）")},
            },
            json_t{"addr"}),
        tool("memko_watch_poll",
             "取走硬件监视点命中列表，自动附带：模块归属（module/module_base/module_offset）、"
             "调用栈回溯（stack，FP 链最多 5 层）、预反汇编 pc±16 条（disasm）",
             json_t::object(), json_t::array()),
        tool("memko_watch_inject",
             "调试：手动构造一条命中（pc/fp/sp/lr）走完整 enrich 管道（模块/回溯/反汇编），"
             "用于在没有真实命中时校验日志与反汇编格式",
             json_t{
                 {"pc", prop("string", "命中 pc（十六进制）")},
                 {"fp", prop("string", "frame pointer x29（十六进制，回溯起点）")},
                 {"sp", prop("string", "sp")},
                 {"lr", prop("string", "link register x30")},
             },
             json_t::array()),
        tool("memko_watch_clear",
             "停止硬件监视点。给了 addr 只停这一个断点（其余保留），"
             "不给 addr 则全停并 detach 目标全部线程",
             json_t{
                 {"addr", prop("string", "只停这一个断点的地址（十六进制 0x...）；不给=全停")},
             },
             json_t::array()),

        // ---- 反汇编（Capstone ARM64） ----
        tool("memko_disassemble",
             "反汇编目标进程内存（Capstone ARM64）。返回结构化指令列表："
             "地址/字节/助记符/操作数/注释。断点命中后对 pc 反汇编 ±32 条即可分析写者代码。",
             json_t{
                 {"addr", prop("string", "起始地址（十六进制 0x...）")},
                 {"length", prop("integer", "反汇编长度（字节，默认 64，上限 4096）")},
             },
             json_t{"addr"}),

        // ---- 系统 ----
        tool("memko_status", "会话状态：内核通道、冻结数、安全模式等", json_t::object(),
             json_t::array()),
        tool("memko_shell", "在设备上执行白名单 shell 命令（需配置 shell_enabled=true）",
             json_t{
                 {"cmd", prop("string", "命令（白名单：ps/ls/cat/dumpsys/getprop/id）")},
             },
             json_t{"cmd"}),
        tool("memko_device_info", "设备信息：架构/root/agentd 版本/驱动状态", json_t::object(),
             json_t::array()),

        tool("memko_module_unhide",
             "解除内核模块隐身，让 rmmod 重新可用（换驱动版本不必重启设备）。"
             "两个 KO 都开了 CONFIG_HIDE_BY_DEFAULT：init 里把模块从内核 module "
             "链表摘掉，于是 rmmod 永远报 module not found、module_exit 永不执行、"
             "/proc 节点永久残留。\n"
             "**本命令只解除隐身，不卸载**：真正卸载要先停 agentd（/proc 节点被占用时 "
             "rmmod 会失败），再在设备上执行 rmmod <模块名>。两步分开是有意的 —— "
             "卸载不可逆，不该由一条远程命令顺带做掉。",
             json_t{
                 {"module", prop("string", "要解除隐身的模块：mem=内存模块 brk=断点模块",
                                 "\"enum\":[\"mem\",\"brk\"]")},
             },
             json_t{"module"}),

        // ---- AI 标注库（跨会话记忆） ----
        tool("memko_annotate_add",
             "保存/更新一条字段标注（AI 逆向发现字段后调用；按 tag 去重，持久化到本地 JSON）。"
             "推荐带 module+module_offset（进程重启地址会变，模块偏移可重定位）",
             json_t{
                 {"tag", prop("string", "字段名（唯一键，如 coins/hp/pos_x）")},
                 {"description", prop("string", "字段说明（如 金币数量）")},
                 {"address", prop("string", "发现时的绝对地址（十六进制 0x...）")},
                 {"module", prop("string", "所属模块（如 libgame.so）")},
                 {"module_offset", prop("string", "模块内偏移（0x...，可重定位）")},
                 {"type", prop("string", "值类型 byte/word/dword/qword/float/double")},
                 {"size", prop("integer", "字节数")},
                 {"frozen", prop("boolean", "是否冻结")},
                 {"confidence", prop("number", "置信度 0~1")},
                 {"notes", prop("string", "分析备注")},
             },
             json_t{"tag"}),
        tool("memko_annotate_list", "列出全部/指定字段标注",
             json_t{{"tag", prop("string", "按 tag 过滤（空=全部）")}}, json_t::array()),
        tool("memko_annotate_get", "取单个标注", json_t{{"tag", prop("string", "字段名")}},
             json_t{"tag"}),
        tool("memko_annotate_remove", "删除标注", json_t{{"tag", prop("string", "字段名")}},
             json_t{"tag"}),
        tool("memko_annotate_context",
             "生成标注上下文纯文本（会话开始/分析前调用，注入到 AI 上下文）",
             json_t{{"tag", prop("string", "只注入该 tag（空=全部）")}}, json_t::array()),

        // ---- MEMKO-TOUCH 内核虚拟触摸 ----
        // 坐标/时长带 minimum/maximum：负数、NaN、超限在 schema 层就拒（stdio 直调由
        // session.cpp 的同名校验兜底，上限常量在 shared/wire_protocol.h）。
        tool("memko_ghost_tap",
             "内核虚拟触摸注入：单点 tap（display 逻辑坐标，竖屏 X 0-1199 / Y 0-2607；"
             "经 rw-driver 注册的 memko-touch 虚拟 input 设备注入）",
             json_t{
                 {"x",
                  prop("integer", "display X（竖屏 0-1199）", "\"minimum\":0,\"maximum\":16383")},
                 {"y",
                  prop("integer", "display Y（竖屏 0-2607）", "\"minimum\":0,\"maximum\":16383")},
                 {"hold_ms",
                  prop("integer", "按下保持毫秒（默认 120）", "\"minimum\":0,\"maximum\":60000")},
             },
             json_t{"x", "y"}),
        tool("memko_ghost_swipe", "内核虚拟触摸注入：滑动（display 坐标，线性插值）",
             json_t{
                 {"x1", prop("integer", "起点 X", "\"minimum\":0,\"maximum\":16383")},
                 {"y1", prop("integer", "起点 Y", "\"minimum\":0,\"maximum\":16383")},
                 {"x2", prop("integer", "终点 X", "\"minimum\":0,\"maximum\":16383")},
                 {"y2", prop("integer", "终点 Y", "\"minimum\":0,\"maximum\":16383")},
                 {"ms",
                  prop("integer", "滑动时长毫秒（默认 300）", "\"minimum\":1,\"maximum\":60000")},
             },
             json_t{"x1", "y1", "x2", "y2"}),

        // ---- UI 联动 ----
        // 场景：人在 memko-ui 里手动搜了一串值，然后切到 AI 这边说"帮我看看这个"。
        // 没有这两个工具时，AI 只能反问"你搜的是什么值/哪个地址"；
        // 有了就直接读到。
        tool(
            "memko_context",
            "读取 PC 界面（memko-ui）当前的工作上下文：目标进程、**人手动输入的搜索值/类型/区域**、"
            "结果条数、选中的那一行地址与值、最近动作、日志尾部。"
            "另附设备侧实时的 result_count。memko-ui 没运行时仍返回它最后的状态并标 stale。"
            "用户提到\"我刚搜的\"、\"这个地址\"、\"我选中的\"时先调它，不要反问。",
            json_t::object(), json_t::array()),
        tool("memko_ui_command",
             "让正在运行的 memko-ui "
             "执行一个动作（人不用手动重敲参数）。只覆盖\"看\"和\"定位\"类操作，"
             "不含 write/freeze —— 改内存走 memko_write。"
             "op 说明：attach(pid) / search(value,type,region) / search_range(min,max,type,region) "
             "/ "
             "fuzzy_init(type,region) / refine(op) / select(addr) / read(addr) / export(csv) / "
             "refresh",
             json_t{
                 {"op", prop("string", "动作名",
                             "\"enum\":[\"attach\",\"search\",\"search_range\",\"fuzzy_init\","
                             "\"refine\",\"select\",\"read\",\"export\",\"refresh\"]")},
                 {"args",
                  prop("object", "动作参数，见 op 说明。例如 search 传 "
                                 "{\"value\":\"100\",\"type\":\"dword\",\"region\":\"all\"}")},
             },
             json_t{"op"}),
    };
    return defs;
}

const std::vector<tool_def_t> &tool_defs() { return build(); }

} // namespace gg
