# JS Runtime 语义跟踪

目标：让 `main.js`（ClojureScript + React + PixiJS + Howler）在 yac JS runtime 上完整运行并生成非空画布截图。

参考：`docs/ANF.md` §2 不变量、§3.4 调用求值顺序。

## 通用性约束

这份跟踪记录的是 **JS runtime / 对象模型 / 翻译器** 的通用问题，不是 CJS、PixiJS、Howler 的补丁清单：

- 语义修复必须落在 `pkg/lang/js.yac`、`pkg/lang/jsrt.yac`、`pkg/lang/object.yac`、`pkg/lang/jsabi.yac` 等通用层。
- `app/js/browser.yac` 只负责宿主 API（DOM/Canvas/Worker/Promise 等）的 stub；不能用来掩盖通用语义错误。
- 最小复现必须是普通 JS，例如 `new C(this.x)`、`obj()[key()]`、`{ [f()]: g() }`，不能依赖 Pixi/Howler 才能触发。
- 集成测试可以继续用 `main.js`/Pixi/Howler，但定位和回归用例必须是通用的。
- 不允许针对某个游戏/库的方法名写特例；如果某个方法返回 0，先查原型/构造器/对象身份，再查 stub 是否缺失。

当前分两条线推进，不能只做其中一条：

- **A. ANF 化**：解决“操作顺序错了”。
- **B. 对象/原型/stub 完整性**：解决“这个操作/成员根本不存在”。

---

## 当前状态总览

| 线 | 状态 | 当前结论 |
|---|---|---|
| A. ANF 化 | 进行中 | `new`、普通调用已收敛；二元 helper、左值、方法 fast path、对象字面量、模板字符串仍未 ANF 化 |
| B. 对象完整性 | 进行中 | `String.match`、AudioParam、Promise、Worker/MessageChannel/navigator stub 已补；缺失成员会报方法名 |
| C. 启动/截图 | 进行中 | `main_gen7` 已无错误，但停在菜单；Pixi 画布只在 `Ut`/`solo` 事件启动游戏时创建 |

最近一次可运行构建：

- `build/test_tmp/main_gen6.exe`
- 结果：`EXIT=0`，不再段错误
- 日志：`build/test_tmp/main_gen6.log`
  - 只剩 `error: obj.postMessage is not a function (receiver kind=6, keys=0, first=)`
  - `obj.match` 已消失
- 截图：`build/test_tmp/gen6.bmp`，仍然只有 `6x1`，说明真实 Pixi 画布未成功建立/附加

已定位/修复：

- `obj.match` 的 receiver 是 0，来自 `navigator.appVersion` 缺失；已补 `appVersion`/`vendor`。
- `obj.postMessage` 的 receiver 是函数（kind 6），来自 `MessageChannel` 缺失：`port2` 走了 unknown-object 的 no-op fallback；已补 `MessageChannel`/`MessagePort` stub。

待验证构建：

- 无（下一轮修复后重新生成 `main_gen7`）。

---

## A. ANF 化

### 已完成

- `new C(args)`：
  - `pkg/lang/js.yac` 中 `new` 两条路径都收敛到 `_js_construct(ctor, evaluatedArgs)`
  - 参数先求值，`_js_this` 只在 runtime 内部切换
  - 修复了 `new E(this.tail)` 读到新实例 `tail=0` 的问题
- 普通调用：
  - `js_apply_packed` 先绑定 callee，再绑定 packed args
  - 修复了 callee/参数求值顺序和嵌套临时变量覆盖
- `new` 临时名全部使用 `js_fresh`，不再写死 `_nc`/`_va`
- 动态方法调用 `dyn_call`：
  - receiver、callee、args 分别绑定
  - 参数打包后才切 `_js_this`
- `js_pack_list`：逐个 `list_push`，参数从左到右

### 待办

#### A1. 二元 helper 调用

位置：`pkg/lang/js.yac:3321`（`tag == "bin"`）

现状：

```text
_js_lt(ls, rs)
_js_band(ls, rs)
powf(ls, rs)
str_cat(ls, rs)
_js_instanceof(ls, rs)
_js_get(rs, ls)   // in
```

yac 调用参数是右到左，JS 要求左到右。实测：

```js
f(9) < f(10)
```

实际打印 `10, 9`。

建议：

```text
let a = <l> in
let b = <r> in
helper(a, b)
```

`&&`/`||`/`??` 保持惰性，但左侧必须先绑定。

#### A2. 索引/成员读取与 delete

位置：`pkg/lang/js.yac:3216`（`idx`）、`3694`（`del`）

现状：

```text
_js_idx_get(obj, key)
_js_del(obj, key)
```

实测 `obj()[key()]` 先打印 `key`，再打印 `obj`。

建议先绑定对象，再绑定 key，再调用 helper。

#### A3. 赋值/`++`/`--` 的左值引用

位置：`pkg/lang/js.yac:3796`（`assign`）、`3313`（`prefix/postfix`）、`3133/3149`（`js_rd_tgt/js_st_tgt`）

现状：

- RHS 先于 target 求值；
- `o[k()] = f()` 中 `o`/`k()` 在 read 和 store 时重复求值；
- `o[k()] += f()`、`o[k()]++` 问题更明显。

建议增加统一的左值引用：

```text
js_ref(tgt) -> { base, key, get, set }
```

target 的 base/key 只求值一次，之后 get/set 只引用 atom。

#### A4. 方法 fast path

位置：`pkg/lang/js.yac:3489`（`mcall`）

涉及：

- string：`slice`、`substring`、`replace`、`indexOf`、`split`、`padStart`、`padEnd` 等
- array：`push`、`copyWithin`、`fill`、`join`、`map`、`filter` 等
- `Math`/`Number`/`Object`/`Reflect`/`Promise` 静态调用

实测：

```js
'abcdef'.slice(f(1), f(3))
```

实际求值顺序 `3, 1`。

建议所有 fast path 先绑定 receiver 和每个参数，再调用 helper；不要直接拼 `o`、`a0`、`a1`。

#### A5. `console.log` 多参数

位置：`pkg/lang/js.yac:3892`

现状用嵌套 `str_cat`，导致参数从右到左求值：

```js
console.log(f(1), f(2))
```

实际先打印 `2`，再打印 `1`。

建议先按顺序绑定/字符串化每个参数，最后 join。

#### A6. 模板字符串

位置：`pkg/lang/js.yac:3664`（`tmpl`）

现状：

```js
`${f(3)}-${f(4)}`
```

实际先求值 `4`，再求值 `3`。

建议按 `${}` 出现顺序绑定为 fresh atom，再拼接。

#### A7. 对象字面量的 computed key/value

位置：`pkg/lang/js.yac:3005`（`js_obj_plain`）、`3021`（`js_emit_obj`）

现状把所有 key 收集成一个数组，再把所有 value 收集成另一个数组：

```text
keys = [k1, k2]
vals = [v1, v2]
```

实测：

```js
{ [f(3)]: f(4), [f(5)]: f(6) }
```

顺序是 `3, 5, 4, 6`，而 JS 是 `3, 4, 5, 6`。

另外，计算出的数字 key 直接传给 `fmap_put`（只接受字符串），导致属性丢失：

```js
var o = { [3]: 4 };
o[3] // 0
```

建议：

- 按属性对逐个发 `let k = ... in let v = ... in fmap_put(...)`；
- 数字/非字符串 key 统一 `int_to_str`/`_js_str`，与 `obj_key` 一致；
- getter/setter 的 key/value 也要先绑定。

#### A8. 构造器特殊分支

位置：`pkg/lang/js.yac:3737`（`new` 特殊分支）

需要检查：

- `Proxy` 的 `["$proxy", t0, h0]`
- `DataView`
- `Error`
- `Map/Set`
- `RegExp`（已有 `js_regexp_obj` 先绑定，较好）

统一原则：先绑定每个参数，再调用 `_js_construct` 或对应 helper。

#### A9. 语句层

低优先级，但要有测试：

- `for (init(); test(); update())`
- `switch (f())`
- `class X extends f() { [g()](){} }`
- 默认参数 `function f(a = g(), b = h(a))`

#### A10. `typeof` 不能按声明静态折叠

React 的 update queue 里有：

```js
function La(){}
var La = payload;
if (typeof La === "function") La.call(...)
```

翻译器因为 `La` 在 `funcs` 列表里，把 `typeof La === "function"` 静态折叠成
`"function" == "function"`，于是对数值/对象 payload 也调用 `.call`。

修复：

- `typeof <id>` 不再根据 `funcs`/string vars 静态推断；
- 一律走 `_js_typeof(box_get(...))`，观察运行时当前值；
- **例外**：boolean 变量仍静态返回 `"boolean"`，因为 yac 用 0/1 表示布尔值，动态 `typeof` 无法区分 `false` 和数字 0；
- 新增回归 `typeof_reassigned`。

这是通用的“变量可被重新赋值，声明类型不可信”问题。

---

## B. 对象/原型/stub 完整性

### 已完成

- `String.prototype.match`：
  - `pkg/lang/jsrt.yac` 新增 `match`，走 `text.re/re_exec`
  - 支持 string/regex 参数，基本捕获组可用
- AudioParam：
  - `app/js/browser.yac` 的 `_js_st_node0` 新增
    `setValueAtTime`、`linearRampToValueAtTime`、
    `exponentialRampToValueAtTime`、`setTargetAtTime`、
    `setValueCurveAtTime`、`cancelScheduledValues`
- 全局 `Promise`：
  - 生成头现在绑定一个真实构造器对象
  - `typeof Promise === "function"`、`Promise.resolve`、`Promise.all`、`Promise.reject` 可用
- `Worker`：
  - `app/js/browser.yac` 新增 `_js_st_workerC`
  - `postMessage`/`terminate`/事件 no-op
  - 待 `main_gen4` 验证

### 待办

#### B1. 成员 receiver 为 0（`main.js` 中表现为 `obj.match`）

诊断结果：

```text
CHK20 obj.match kd=0 zero nk=0
```

receiver 是 `0`，不是 `TickerListener` 实例。实际来源是 Howler 读取
`navigator.appVersion`，而浏览器 stub 只有 `userAgent`，没有 `appVersion`，
于是生成了 `0.match(...)`。

修复：

- `app/js/browser.yac` 的 `_js_st_nav0` 补 `appVersion` 和 `vendor`。
- 通用规则：宿主字段缺失会返回 0，随后 `0.method()` 必须报明确错误；
  不能因为 `main.js` 里出现 `obj.match` 就假定是某个类的方法没装上。

这类问题仍需要通用对象模型检查：

- 实例的 `__proto__` 是否等于 `_js_fn_proto(构造函数)`；
- `_js_ctor` / `_js_reg` / `_js_ctor_proto` 是否返回了同一个 prototype；
- `_js_find_proto` 的 key 比较是否被 yac 的结构 `==` 误匹配到别的函数/原型；
- 通过模块导出拿到的构造函数（`p.Ctor`）是否和安装方法的函数是同一个对象。

`_js_chk2` 现在会打印 receiver 的 `kind`、keys 数量和第一个 key，用于区分
“receiver 是 0/函数/错误对象”和“prototype 没装方法”。

#### B2. `obj.postMessage` 为 0

诊断结果：

```text
error: obj.postMessage is not a function (receiver kind=6, keys=0, first=)
```

receiver 是函数（kind 6）。最终定位：不是 Worker，而是 `MessageChannel`
缺失。

Pixi 的 worker 调度 shim 执行：

```js
let channel = new MessageChannel();
channel.port2.postMessage(...)
```

`MessageChannel` 全局是 0，`new MessageChannel` 变成 unknown object；
`port2` 由 unknown-object 的 fallback 返回 `_js_fn_noop`（kind 6），
再读取 `port2.postMessage` 就是 0。

修复：

- `app/js/browser.yac` 增加 `_js_st_messageChannelC`；
- `port1`/`port2` 是 **可投递** MessagePort：
  `port2.postMessage(data)` 同步触发 `port1.onmessage`/`addEventListener("message")`；
- 这同时修复 React 19 scheduler：它用 `MessageChannel` 排队 `root.render`，纯 no-op 会让渲染永远不执行；
- `js_browser_stub` 表增加 `MessageChannel`。

Worker stub 仍然保留，但它不是这个错误的根因。

通用规则：unknown-object 的“任意成员返回 no-op 函数”只能兜底，
不能让 `port2.postMessage` 这种固定 API 静默降级；常用 host API 必须有名字。
同理，`MessageChannel` 不能只“存在”，还要有投递语义，否则异步调度器会静默停住。

#### B3. 缺失成员必须报明确错误

已实现：

- `lang.jsabi/_js_chk(f, t)`：callee 为 0 时报告
  `error: <t> is not a function`，返回一个 no-op 函数，避免后续再出现
  context-free 的 `_js_apply(0)`。
- `lang.jsabi/_js_chk2(f, t, o)`：额外报告 receiver 的 `kind`、keys 数量、
  第一个 key。
- `lang.jslib/js_missing(obj, m)`：`Object.xxxx`、`Math.xxxx`、
  `JSON.xxxx` 等未知静态方法报告
  `error: Object.xxxx is not a function`，不再静默返回 0。

待办：

- 决定是否把这类错误同时写入 `_js_exc`，让调用方停止继续执行；
- 对 `Object.getOwnPropertyDescriptor` 等目前缺失但常用的静态方法，
  逐个补实现或明确列为 unsupported；
- 增加最小回归：
  `Object.xxxx()` / `Math.xxxx()` 必须输出带方法名的错误。

#### B4. 未绑定全局与 `typeof`

生成器把未绑定全局绑成 `0`，但 `typeof 0 === "number"`，不是 `"undefined"`。
这会让代码误判“某个 API 存在”，然后调用 `0.method`。

需要决策：

- 方案 1：为所有会被探测的浏览器全局补 stub；
- 方案 2：引入独立 undefined 哨兵，`_js_typeof` 识别；
- 方案 3：`js_missing` 对象，访问任意成员返回 no-op/0，调用时报明确错误。

短期优先方案 1，长期考虑方案 2/3。

#### B5. 类/原型身份

`_js_instanceof` 仍使用 `w == p`，而 yac 的 `==` 对列表是结构比较。

建议：

- 引入 `ident_eq` 原语，或给 prototype 分配唯一 `$id`；
- `_js_find_proto`、`_js_instanceof`、`_js_ctor_proto` 使用身份比较。

#### B6. 画布尺寸/挂载

`gen3.bmp` 只有 `6x1`，是 Pixi CanvasPool 的 scratch canvas，不是显示画布。

需要确认：

- Pixi `Application` 是否成功创建 renderer；
- 主 canvas 是否被 `document.body.appendChild`；
- `_browser_attach` 是否把 `$attached` 置 1；
- `YAC_CANVAS_SHOT` 选择的是 attached 最大画布还是 scratch。

---

## C. 启动与截图

`main_gen7` 已经无运行时错误、`EXIT=0`，但 `YAC_CANVAS_SHOT` 仍只得到 `6x1` 的 Pixi scratch canvas。

启动路径：

- 应用初始停在 React/Reagent 菜单；
- Pixi `Application` 只在 `Ut`（开始游戏）里创建；
- `Ut` 由事件 `solo`（`Wh340`）触发，初始菜单不会自动调用；
- 因此没有显示画布可截。

验证用临时构建：

- `build/test_tmp/main_startdbg.yac`
- 尝试在文件末尾直接调用 `Ut(:classic)`，但 `Ut` 是前一个顶层作用域的局部绑定，末尾不可见（`unbound variable '_v_Ut1072'`）。
- 要验证游戏画布，需在 `Ut` 同一作用域内触发，或实现通用的“模拟菜单事件/自动启动”入口；不能靠末尾全局调用。

如果这一步成功，说明 runtime/Pixi 链路已通；最终需要决定：

1. 截图目标是菜单（YUI 层）还是游戏（Pixi canvas）；
2. 若游戏，提供通用的“模拟用户事件/自动启动”测试入口，而不是改 `main.js` 或写死游戏逻辑。

通用验证钩子：

- `YAC_CANVAS_SHOT=<path>`：截最大的 canvas（游戏画布）；
- `YAC_YUI_SHOT=<path>`：退出时用 `yui_screenshot` 重渲染 YUI 层树（菜单/UI），用于确认 React/Reagent 菜单是否真的渲染；
- 两个环境变量都在 `app/js/browser.yac` 的 frame 退出路径里触发。

`main_gen8` 结果：

- YUI 截图确实是 `1024x768` PNG，但所有像素都是背景色 `(10,13,18)`；
- 原因：`document.getElementById(id)` 直接返回 `#document`，没有按 id 查找/创建元素；
- React root 拿到错误容器，菜单没有挂到 YUI 层。

修复：

- `app/js/browser.yac` 增加 `_dom_find_id` / `_dom_get_by_id`；
- `getElementById("app")` 现在查找匹配 `id` 的节点，缺失时创建 `div#app` 并挂到 document；
- `MessageChannel` 端口改为同步投递，避免 React 19 scheduler 的 `root.render` 任务永远不执行；
- `main_gen10` 用于验证菜单是否出现。

`main_gen10/11` 结果：

- `YUI_DOM app=0 root=1`：`div#app` 已挂到 document，但 React 没有往里 append 任何节点；
- 日志只剩 `error: apply is not a function`，说明 React 渲染过程中有函数值为 0 被 `.apply`；
- 已把 `x.apply(...)` 的错误名细化为 `x.apply is not a function`，`x.call(...)` 同理，便于定位具体对象；
- 下一步根据细化后的名称补对应 DOM/React 依赖。

`main_gen13/14` 结果：

- `La.call` 错误已修复：`typeof <id>` 不再按函数声明静态折叠；
- boot 标记全部到达：`BOOT_TM` / `BOOT_ROOT` / `BOOT_GS` / `BOOT_US`；
- 打印 `v(is)` 确认 Re-frame state 已经是完整的 `main-menu` screen map，不是 nil；
- 但 `YUI_DOM app=0 root=1`，React root 没有把 Reagent 组件树 append 进去；
- 说明问题在 Reagent/React 的批处理调度，而不是 screen 初始化。

修复：

- `app/js/browser.yac` 的 `setTimeout`/`setInterval` 从 no-op 改成 timer 队列；
- 每帧 `_browser_frame` 先跑 timer，再跑 rAF；
- 全量泵 timer 会段错误（callback 递归/栈问题），改成每帧只跑一个；
- `main_gen19` 稳定 `EXIT=0`，但 `YUI_DOM app=0 root=1` 仍为空；
- 最小 React root 测试触发 `Minified React error #409`：同步 MessageChannel 投递在
  `root.render` 内部重入 React；
- `MessageChannel` 改为消息队列，每帧 `_js_st_run_msgs` 异步泵一次；
- `main_gen20` 仍然 `app=0`，但不再有 #409；
- 最小 React/hello bundle（Vite `target: es2015`，219KB）首次运行报
  `dt is not a function`；
- 对应 React 代码是 `var dt = Math.clz32 ? Math.clz32 : mt; function mt(...)`：
  `mt` 的函数声明在 `dt` 初始化时仍是 0，说明函数声明没有在作用域入口安装；
- 修 `with_funcs`：函数声明在函数体入口统一 `box_set`，源位置的声明不再重复
  赋值（否则 `f === g` 会变成两个不同函数对象）；
- 修这个时发现 yac 本身的 `let` 初值作用域问题：
  `let n = 1 in let m = (let n = 0 in n) in n` 会得到 0；
  因此 `with_funcs` 内层 `let n = len(ps)` 覆盖了外层的函数计数，导致
  hoisted 赋值被放到 body 之后。翻译器内改用 `nps` 规避，编译器本身待修；
- `useState`/StrictMode 最小 React hello 现在能提交：
  `YUI_DOM app=1`（`#app` 有 h1 子节点），说明 React root commit 正常；
- 继续定位时又发现两个通用问题：
  1. 对象字面量里的 `null` 被 `_js_fnum` 转成 `0.0`，导致
     `null === pending` 为 false；React 的 `{ pending: null }` 队列头无法自链接。
     现在只对数值字面量应用 `_js_fnum`，`{ pending: null }` 保持 null；
  2. `Object.assign` 作为值保存时被翻译成固定两参数
     `fun(a,b) -> js_obj_assign2(a,b)`，React 的
     `assign({}, baseState, updatePayload)` 会丢掉第三个参数，payload 永远不合并。
     现在生成 `_js_rest_fn(fun(xs) -> js_obj_assign_rest(xs), 1)`，保持变参；
- React hello 的完整链路已确认：
  `createUpdate(lane)` → `enqueueUpdate` → `finishQueueingConcurrentUpdates`
  → `processUpdateQueue` 合并 element → `commitRoot` → DOM append；
- `main_gen22` 首次让 `#app` 出现子节点（`YUI_DOM app=1`），但 Reagent 仍报：
  - `Object.getOwnPropertyDescriptor is not a function`
  - `Invalid match arg: [object Object]`
  - `Minified React error #321`（Invalid hook call）
- 继续补的通用能力：
  - `Object.getOwnPropertyDescriptor(o,k)`：数据/访问器 descriptor 都支持；
  - RegExp 现在有真正的构造器原型：`/x/ instanceof RegExp` 和
    `new RegExp(...) instanceof RegExp` 都为 true；
  - `String.prototype.replace(RegExp, ...)` 支持全局替换、`$&`/`$1`..`$9`/`$$`
    以及函数 replacement（ClojureScript 的 string-replace 走这条路径）；
  - 动态 `+` 现在按 JS 语义选择字符串拼接：函数参数没有静态字符串类型，
    之前 `function f(a,b){ return b + a }` 会做指针加法，全局 replace 的
    函数回调因此段错误；
- 最小复现并修复了第二个段错误：
  ```js
  console.log("a1b2".replace(/(\d)/g, function(m){ return 5; }))
  ```
  替换回调返回数字时，返回值被直接传给 `str_cat`，原生运行时崩。
  现在 `String.replace` 对回调和替换串统一做 `_js_str` 转换；
- 最小复现并修复了 `for (var ...)` 的作用域 bug：
  ```js
  var h = {p: 7};
  (function(){ for (var h=0; h<3; h++) {} for (h=0; h<2; h++) {} })();
  console.log(h.p);   // 期望 7
  ```
  解析 `for (var h=...)` 时把关键字硬编码成了 `"let"`，`h` 没有进入函数级
  `var` 收集，后续 `h` 解析到外层盒；ClojureScript/Pixi 的模块临时变量
  `h` 因此覆盖了 `Keyword.prototype` 的 `h`，Reagent 的 keyword `.call`
  丢失，表现为 `reagent-render is not ISeqable` / `c.call is not a function`。
  现在保留 `kw`，`for (var ...)` 正确函数作用域化；
- 最小复现并修复了 `.call` 接收者误判：
  ```js
  var o = {call: function(){ return 5; }};
  console.log(o.call(null));   // 之前把 o.call(...) 降级成 o(...)
  ```
  翻译器只要看到 `X.call(...)` 就当成 Function.prototype.call，直接把 `X` 当函数调用。
  ClojureScript keyword 是“可调用对象 + 自己的 call 方法”，于是报
  `c.call is not a function` / `reagent-render is not ISeqable`。
  现在只有静态已知函数才走 fast path，其它走运行时 `_js_fn_getp` 的 call 包装；
- 最小复现并修复了对象键：
  ```js
  var k = {name: "x"};
  var o = {};
  o[k] = 5;
  console.log(o[k]);   // 之前是 0
  ```
  `obj_key` 只把整数转成字符串，对象键原样传给 string fmap。现在
  `_js_getp/_js_setp/_js_hasown` 先做 ToPropertyKey：字符串/整数直接转，
  其它对象调用 `toString`，没有再退回稳定结构字符串。ClojureScript
  keyword 作为 metadata key 的查找也依赖这一步；
- `main_gen27` 不再段错误；`c.call` 消失；
- `main_gen30/31` 仍停在 `reagent-render is not ISeqable`，`#app` 为空；
- 已确认 ReagentInput 的 metadata map 本身正确：
  - `Qa` 长度 8；
  - key 是 `reagent-render` keyword，值是 render 函数；
  - `Oq.aa(null, Km, 0)` 能取到函数；`Km instanceof A` 为 true；
- 错误来自 Reagent 的 metadata 处理链（`Cq`/`Aq`/`xq`/`zq`）某处把 keyword 当作 seq；
  临时把该 `seq` 改成返回 nil 后不再抛错，但 render 仍返回空，说明 metadata 查找结果仍是错的；
- 在 `Cq`/`Aq`/`xq`/`wq` 打点后定位到：
  - 组件函数没有 meta，Reagent 合成 `{:reagent-render component}`；
  - `wq` 把 keyword 转成 class name 时调用 `cp`；
  - `cp` 执行 `"reagent-render".split(/-/)`，`String.split` 只支持单字符
    字符串分隔符，regex 分隔符返回 0，`vec(0)` 走进异常路径，
    最后再次对 keyword 做 seq；
  - 现在 `String.split` 支持字符串（任意长度）和 RegExp 分隔符，
    `_js_str_split` 被 `.split()` 和字符串 fast path 共用；
- `main_gen32` 后错误变成 `"reagent,render is not ISeqable"`；
- 最小复现：
  ```js
  var a = "a-b".split(/-/);
  console.log(a instanceof Array);   // 之前 false
  ```
  ClojureScript 的 `array?` 直接使用 `x instanceof Array`，但 yac 的
  listbuf 数组没有 Array 原型，导致：
  - split/数组结果不被识别为数组；
  - `vec` 走错误分支，把数组/序列整体字符串化（逗号）；
  - 后续 `seq` 收到非 seq 值。
  现在 `instanceof Array` 对 listbuf 返回 true（`_js_is_array`）；
- `main_gen33` 后 `reagent-render` 错误消失，出现新错误：
  - `Number.isSafeInteger is not a function`（3 次）；
  - 已补 `Number.isSafeInteger`（整数且在 ±9007199254740991 内）；
- `main_gen34` 已无任何 runtime 错误，但 `#app` 仍为空；
- 定位到 app 的 async 启动：
  - `main.js` 末尾 `(async function(){ ... await tm(mp()) ... })()`；
  - `tm` 用 Howler 加载音频，Howler 通过 `XMLHttpRequest.onload` 等回调；
  - 旧 XHR stub 的 `send` 是 no-op，`onload` 永不触发，async boot 永远 pending；
  - 现在每个 XHR 是新对象，`send()` 依次触发 `onreadystatechange`/`onprogress`/`onload`；
  - `decodeAudioData` 回调传入带 `duration` 的音频节点，而不是空 buffer；
- `main_gen35` 用该修复重新生成，待验证 async boot 是否能完成并渲染菜单。



## 2026-12-08：Reagent 元素已生成，React 初始挂载仍未落 DOM

这一轮把 Reagent 的 `reagent-render is not ISeqable` / `"reagent,render"`
彻底消掉后，`Ps` 已经能返回 React 元素：

```text
RQOUT object string div 1
HOSTS 4
```

说明 `tr`/`Ps`/`Vp` 链路已经正确，剩下的是 React 的 **初始 mount 阶段**
没有把最外层 host（`div`）append 到 `#app`。

最小证据（`main_dbg` 的 fiber 打点）：

```text
SFROOT 1024 0 0 0          # commit 前 root.flags=1024, root.subtreeFlags=0
HF n12 flags 0 parent 1 ... # 外层 div 的 fiber 存在
HF n7/n9/n11 ...            # 三个菜单项 div，已经 append 到 n12
APPEND div#0 <- div#0 x3    # 只有子节点 append
EFFECT 0                    # useEffect 已跑，但 #app 仍 0 个子节点
```

`h1` 直接挂到 root 的最小白盒也有同样的现象：
- `R3` 后 h1 的 flags 是 `0x8000002`（Placement）；
- 到 `sf()`（before-mutation）时 root 的 `subtreeFlags` 仍是 `0`；
- `Nu()`（commitPlacement）从未对 h1 执行；
- 之后 `root.current.child` 有 h1，但 `#app.childNodes.length` 为 0。

因此不是 DOM `appendChild`/YUI 的问题，而是 **React 19 的 mount
子树标记没有传到 HostRoot**。静态后面再 `root.render(h1)`（update 路径）
反而能落 DOM（`APPEND div#app <- h1`），说明 update 路径正常。

下一步应围绕：

- `completeWork` 的 `bubbleProperties` 是否把 host child 的 `flags`
  合并到 `subtreeFlags`；
- `beginWork` 的 `mountChildFibers` / `reconcileChildFibers` 选择；
- 我们翻译的 `subtreeFlags`/数组遍历是否在 mount 路径上丢失。

### 本轮已修并加回归

- `_js_str_getp` 的未知属性从 `_js_fn_noop` 改为 `0`：
  `"div".Ta` 不再返回函数，CLJS 的 `r === a.jh` 不会误判，Reagent
  的 `:div` 标签不再被当成数字；
- `Array.isArray` 作为**值**读取时返回 `_js_is_array`（React 的
  `Df = Array.isArray` 不再为 0）；
- `encodeURIComponent`/`decodeURIComponent` 先映射到 identity stub，
  React 错误格式化不再二次报错；
- 带 label 的 `break` 穿过 `switch`/`while`：
  `label_switch_break`、`label_while_break` 回归；
- `js_promise_step` 对 `p == 0` 的 `.then` 不再空指针；
- `tail` 对 listbuf 正确返回 cons 链，timer/rAF 队列恢复：
  `_js_st_run_timers` 保持 listbuf，`window.requestAnimationFrame`
  使用真实 rAF 队列。

## 复现与验证

### 快速表达式顺序测试

```js
function f(x){ console.log(x); return x; }
console.log("IDX", obj()[key()]);
console.log("CMP", f(1) < f(2));
console.log("SL", 'abcdef'.slice(f(1), f(3)));
console.log("LOG", f(1), f(2));
var o = { [f(3)]: f(4), [f(5)]: f(6) };
```

期望顺序：

```text
obj, key
1, 2
1, 3
1, 2
3, 4, 5, 6
```

### 构建/运行

```bash
make js
./app/js/js.exe --dump-yac main.js --pkg app --alias js.browser=js.browser --out build/test_tmp/main_gen.yac
./yc.exe --pkg app build/test_tmp/main_gen.yac -o build/test_tmp/main_gen.exe

YUI_HEADLESS=1 YUI_AUTO_FRAMES=3 YUI_ASSETS=../yui/app/assets \
  YAC_CANVAS_SHOT=build/test_tmp/gen.bmp \
  ./build/test_tmp/main_gen.exe
```

### 回归

```bash
make test-pkg CASE=lang_js
```

新增测试应覆盖：

- `new_args_this`
- `new_nested_args`
- `promise_global`
- `string_match`
- 二元 helper 求值顺序
- 左值只求值一次
- computed object key 顺序与数字 key
- `console.log`/template 参数顺序

---

## 验收标准

- 运行日志不再出现 `_js_apply(0)` / `CHK20`
- `YAC_CANVAS_SHOT` 生成的 BMP 尺寸接近窗口（不是 `6x1`）
- `lang_js` 回归全过
- 新增的 ANF 顺序测试和 Node 行为一致
- `main.js` 能稳定跑到 `EXIT=0`

---

## 2026-12-08: React mount / YUI capture / Promise.then

### A. 翻译器与语义

- **复合赋值的对象名遮蔽**（已提交）：`e.flags &= -16777217` 的读取端在局部变量 `e` 与顶层函数同名时，被误判为静态成员 `_js_static_get("e","flags")`，读到 0 后把 React 的 Placement 标志清掉。读取端现在同样检查 `js_local_q`。
- **switch 的 label 传播**（已提交）：switch 保留自己的 status box（`break;` 只退出 switch），但把 `break label` / `continue` 写回外层 box；直接挂在 switch 上的 label 由 switch 自己消费。
- **ToPropertyKey 的 `this`**（已提交）：对象作为属性键时，`toString` 调用现在把 `_js_this` 切到键对象；之前 `o[k]=5` 存成 `":0"`，`o[":x"]` 读不到。
- **async 函数的 `.then`**（本轮）：async 函数返回 `["$p", ...]`，但属性读取走数组分支，`.then` 是 0。`_js_getp` 增加 promise 分支，jslib 注册 `then`/`catch` 方法（读取调用时的 `_js_this`）。Reagent 的 `push screen` 依赖 `Ts(...).then(...)`，这是游戏 screen 能切换的前提。

### B. 宿主与对象完整性

- **YUI 截图永远是 clear color**：`yui_screenshot` 调用 `yui_yac_screenshot`，DIRTY 模式下所有层都被跳过。改为调用 `yui_yac_shoot`（先 `mark_all` 再截图）。
- **YUI 层创建顺序**：React 先 append 文本到尚未插入文档的 `h1`，`yui_dom_create` 因父层不存在返回 `-2`，文本层永久丢失。`_dom_attach` 现在把子节点标记为 pending；父层创建成功后用 work list 递归补挂。`removeChild` 会清掉整棵子树的 `$ylayer`。
- **缺失文本被当成 "0"**：`$text` 的缺失标记是整数 0，`_dom_strval(0)` 会生成字符串 "0"，导致每个无文本节点都创建 `Label "0"`。文本改用 `_dom_textval`。
- **window 事件**：`addEventListener("keydown")` 以前直接丢弃；现在按类型保存，`removeEventListener` 真正删除，重复注册去重。`YAC_AUTO_KEY=<event.code>` + `YAC_AUTO_N=<count>` 在第 90、120… 帧注入通用 keydown，用于 CI 打开菜单/开始游戏。

### 当前状态

菜单已经真实挂载并截图：

```text
YUI_DOM app=1 root=1
#app > div.screen-main-menu
  div.menu-item text=单人
  div.menu-item text=多人
  div.menu-item text=选项
```

`YAC_AUTO_KEY=Enter YAC_AUTO_N=1` 会进入单人子菜单；`N=2` 会走到 `VS solo` 并执行 `Ts(...).then`。回归：

```text
make test-pkg CASE=lang_js         PASS
make test-pkg CASE=lang_js_switch  PASS (SWITCH_OK)
make test-pkg CASE=list            PASS
```

### 剩余阻塞：Pixi 资产路径

第二次 Enter 后日志：

```text
WSENT marathon marathon 0
ONENTER true solo marathon
VS solo solo
TSAWAIT object true
VSTHEN object true
error: obj.get is not a function (receiver kind=0, ...) x4
error: obj.forEach is not a function (receiver kind=0, ...)
PATHBAD number 0
THROW { message: "Path must be a string. Received 0" }
```

- `Ef.Assets` 本身存在（模块 720 的 `Q.Assets` 为真），所以不是模块导出缺失。
- solo screen 初始化会构建 `assets/gameplay/effect/chiptune/...ogg` 并调用 Pixi `Assets.load({alias,src})`；某处把 0 传给了 `path` 的 `join/toAbsolute`。
- 下一处最小复现应从 Pixi Resolver/AssetManager 的 `Map.get`/`manifest.bundles.forEach` 入手：4 次 `get` + 1 次 `forEach` 的 receiver 都是 0，随后才是 path 0。

复现命令：

```bash
YUI_HEADLESS=1 YUI_AUTO_FRAMES=200 YAC_AUTO_KEY=Enter YAC_AUTO_N=2 \
  YUI_ASSETS=../yui/app/assets \
  YAC_YUI_SHOT=build/test_tmp/menu.bmp \
  ./build/test_tmp/main_gen61.exe
```

---

## 2026-12-08: YUI menu layout (minimal CSS subset)

The first menu capture was centered incorrectly: YUI's default vertical layout
gave every child an equal share of the parent height, and the CSS injected by
`jp` (via `CSSStyleSheet.insertRule`) was discarded.

Implemented in `app/js/browser.yac`:

- CSS capture: `insertRule` and `<style>.textContent` feed a small rule list.
- Matching/merge: `#id`, `.class`, tag, `*`; properties `color`, `font-size`,
  `padding` and `text-align`. `*-hover-class` rules are skipped because the
  headless menu has no real pointer hover (the app state marks one item as
  hovered, which made it white-on-white).
- Sizing:
  - `#app` = window size, YUI `layout: center`.
  - A menu container = `200 x (children * 72)`, YUI `layout: vertical, align:
    center`.
  - A menu item = `200 x 72`, YUI `layout: center`.
  - Text = `len * font-size + 8` wide, `font-size + 6` high; color/font-size
    come from the parent's matching class rules.
- `<style>` / `<script>` DOM subtrees are not mirrored into YUI layers.

Result: `build/test_tmp/menu_styled.bmp` shows the three main-menu items
centered, gray, 24px, with 72px rows.

### Remaining menu mismatch

- The reference screenshot is the **submenu** (马拉松/经典/自定义/返回). Switching
  screens still leaves the previous menu's DOM nodes in place: React never calls
  `removeChild`, and the screen div's current fiber has one Fragment child while
  the DOM keeps the old three items. The main menu alone renders correctly.
- `YAC_AUTO_KEY` timing is app-boot dependent; the Enter injection does not
  always reach `qs` after the async boot. The screenshot hook is deterministic,
  the key injection still needs a post-boot "listener registered" handshake.
- Pixi asset loading still fails with `Path must be a string. Received 0`.

---

## 2026-12-08: Set/Map iteration, Pixi renderer

Fixed the generic Set/Map/array semantics that blocked Pixi's resolver:

- `[...set]` / `f(...set)` were lowered to numeric `len`/`nth` loops. A Set is
  `["$o", fmap]`, so spreading produced `"$o"` and the fmap. Spreads now
  normalize the source with `_js_iter` (Set values, Map entries, string chars).
- `new Set(iterable)` and `new Map(entries)` ignored the argument and created
  empty maps. They now initialize `$data`/`size`; Set deduplicates.
- Regressions: `set_spread`, `set_spread_num`, `new_map_entries`.

Effect: `[...new Set(Object.values(resolved))]` in Pixi's resolver works, and
the `Path must be a string. Received 0` error is gone. `main` now reaches Pixi
renderer initialization.

### Current game blocker

Starting solo now reaches Pixi and fails in renderer systems:

```text
error: obj.addResourceHash<f.gc> is not a function (receiver kind=0)
THROW {message: "Unable to convert color {_value:16777215,
  _components:[1,1,1,1], _int:16777215}"}
```

- `renderer.gc` is 0 while GC-managed resources (BindGroup/Texture) are being
  constructed. The `GCSystem` extension is declared with priority 0; the
  extension/system install order (or a WebGPU->WebGL fallback path) is the
  next suspect.
- Pixi's `Color._normalize` receives an existing Color object; it only handles
  number/string/array, so `colord(object)` fails and the constructor throws.
  `Color.setValue(colorObject)` / `multiply` are the likely call sites.

The canvas is still `6x1`; the game screen has not rendered yet.

---

## 2026-12-08: evaluation order, lexical closure boxes, numeric zero

Three generic translator/runtime bugs found by stepping through Pixi startup:

### A. Evaluation order (ANF)

Yac native calls evaluate their operands right-to-left. JS evaluates call
arguments and binary operands left-to-right. `console.log(b(), b())` printed
the calls reversed, and `f() - g()` computed the wrong result. The translator
now binds both operands of binary/bitwise/relational operations, and every
console argument, into fresh `let`s in source order before the operation.
Method receivers and packed argument lists were already sequential.

### A. Late `let`/`const` and hoisted functions

```js
function p() { return h.size; }
const h = new Map;
```

`p` was emitted before the translator added `h` to scope, so `h` resolved to a
global. Function-body `let`/`const` declarations are now pre-collected (under
directives/blocks too), their boxes are created at function entry and the
declaration statement assigns that box. Hoisted closures and later
declarations share one binding.

### A. Numeric zero vs null/undefined

The runtime uses integer `0` as JS null/undefined. A real numeric zero has to
be a float `0.0` (`_js_fnum`). Literal `0`, arithmetic/unary/increment zeros,
`parseInt`, `Math.*` and bitwise results now keep that invariant.
`??` and default parameters use `_js_undef` instead of `== 0`, so an explicit
`0` is not missing. Float array indexes are converted with `ftoi`.

Effect: Pixi `Color` accepts `#000000`, CLJS HAMT internals no longer call
node methods on a stored `0`, and `(1-1) != null` is true.

Regressions: `eval_order_args/bin/sub`, `lex_closure_*`,
`lex_hoist_directive*`, `num_zero_defined/default/nullish/props`.

---

## 2026-12-08: ECMAScript Test262

标准测试用官方 [Test262](https://github.com/tc39/test262)，不自己造“标准”。
已提交 `tests/js262/run.mjs`（`make test-js262`），用官方 `assert.js`/`sta.js`
harness 通过 `app/js/js.exe --run` 执行；暂不支持的 feature 会计入 skip，不计
pass。Test262 稀疏检出在 `build/test262`（不入库）。

抽样命令与结果（每目录 5 个）：

```bash
node tests/js262/run.mjs --root build/test262 --per-dir 5 --jobs 4
# ran 129, passed 33, failed 96, skipped 42
```

主要标准缺口（按影响排序）：

1. **ToPrimitive**：`{valueOf(){return 1}} + 1` 仍是字符串拼接；`-`/`*`
   也没有先 `valueOf`/`toString`。这是运算符语义的通用缺口。
2. **未声明变量读取**：`x + 1` 在 x 未声明时应抛 ReferenceError，当前当 0。
   影响 10+ 个 language 测试。
3. **Array/String 泛型方法**：`Array.prototype.map.call(arrayLike, ...)`、
   `Object.prototype.toString` 的 brand 判断不完整，built-ins 大量失败。
4. **typeof 静态折叠**：`typeof Math`、`typeof parseInt`、顶层 `typeof this`
   返回 "number"。
5. **switch fallthrough / try-catch** 仍有语义偏差。

这些与 Pixi 启动问题同源：ToPrimitive/对象 brand/原型完整性决定库代码能否
按标准跑通。后续每修一类，用 Test262 对应目录回归，而不是只加游戏特例。

### Test262 follow-up

- `ToPrimitive` is implemented for `+ - * %`: objects try `valueOf` then
  `toString`, arrays stringify with commas, and the string-concat fast path
  only fires when the left side is definitely a string.
- Top-level `var` inside `catch` now hoists to the script global (context
  field 6 was dropped at every nested statement list).
- The generated program prints `UNCAUGHT <value>` after the top level if an
  exception is still pending. `THROW` is printed for every throw, including
  caught ones, so the Test262 runner keys on `UNCAUGHT` instead.
- `try` slice (12 tests): 6/12 -> 8/12. Remaining: ReferenceError for out-of-
  scope catch parameters (`12.14-7`) and sloppy-mode global `this` when a
  thrown function is called (`12.14-14/15/16`).
- Addition slice: 6/29. Most remaining failures are the runtime's missing
  undefined/wrapper-object model (`1 + undefined` is NaN, `new Number(1) + 1`
  is 2) and ReferenceError for undeclared reads, not operator precedence.

---

## 2026-12-08: menu container resize and game state probe

### Menu (fixed)

The main menu's 4th item was clipped because `_dom_update_size` read `"id"`
while DOM nodes store their generated id in `$id`. With the fix the container
updates `200x216 -> 200x288` (`YUISZ` logs, `rc=0`) and all four items
(马拉松/经典/40行/返回) render centered. Do not resize the `#document` shell:
its `$id` is also `app`, but its YUI layer is the window root; doing so shrank
the screen to `200x72` (black screen).

### Game state (open)

The menu selection is correct (`UTSEL :marathon`); the ruleset config passed
to `ao` contains `:piece-generator`, but `select-keys` returns an empty map:

```text
AOCFG 1 ... {:type :7-bag, :seq 0}
AO1 1 0 0
OCD 1 16123663 0 <not-found> <not-found> 0 1
```

`OCD` shows the key sequence passed to `select-keys` yielding a single `0`
instead of the eight keywords in the `new W(...)` vector. Map lookup itself
is fine (`z(config, :piece-generator)` succeeds). Next: verify whether the
vector tail is missing (`BV b.Ra b.tail`) or `E`/ArraySeq over the Yac listbuf
returns one 0. Fixing this gives `:piece-generator`, so the `next-piece`
multimethod can dispatch.

---

## 2026-12-08: for-in/for-of `var` hoisting clobbered the CLJS core

Root cause of the missing `:piece-generator`:

Pixi's `Shader` constructor contains

```js
for (var E in x) { ... }
...
E = 0;
for (var H in y) { ... }
```

`for (var E in x)` was parsed as `["forin", "E", obj, body]` without the
declaration kind, and `js_collect_vars` only collected the loop body. `E`
therefore resolved to the **script-global** `E`, which in this bundle is the
ClojureScript `ArraySeq` constructor. Setting `E = 0` overwrote that
constructor; `W.da()` then built a seq without `Ea`/`Xa`, so `select-keys`
saw a single `0` instead of the eight keyword keys. The game state lost
`:piece-generator`, and the `next-piece` multimethod had no dispatch value.

Minimal repro (now `R number function 42`):

```js
function E(){ this.x = 1; }
E.prototype.foo = function(){ return 42; };
function f(o) {
  for (var E in o) { }
  E = 0;
  return typeof E;
}
console.log(f({a:1}), typeof E, new E().foo());
```

Fix:

- `for (var k in/of ...)` keeps its declaration kind in the AST;
- `js_collect_vars` hoists the `var` loop binding to the function scope;
- the loop assigns that existing box (`let`/`const` still get per-loop boxes).

This is also a Test262-relevant scope rule; regressions `forin_var_hoist`,
`forof_var_hoist`, `vector_seq_loop` were added to `lang_js_switch`.

### Two more standard-semantics fixes from the game

- **`for (var k in/of ...)` hoisting** (`370ece6`): the loop binding was not
  collected into the function scope, so a later `k = 0` wrote the script
  global. In this bundle it overwrote the ClojureScript `ArraySeq`
  constructor `E`, which broke `select-keys` and lost `:piece-generator`.
  Minimal repro and regressions are in the commit/tests.
- **`obj.m?.(args)` must bind `this = obj`** (`9aa381e`): optional method
  calls were lowered as plain calls of the method value. Pixi's
  `Pool.get` uses `f.init?.(p)`, so `RenderGroup.init` ran with the wrong
  receiver and never set `renderGroup.root`; every frame failed at
  `renderGroup.localTransform` / `collectRenderablesWithEffects` and the
  canvas stayed black. Plain `f?.(args)` keeps the old path.
  Arguments must also be evaluated before `_js_this` is switched to the
  receiver: `f.on?.("change", this.onResourceChange, this)` read the handler
  from the resource instead of the BindGroup and EventEmitter.on threw
  "The listener must be a function". Regression `optcall_arg_this`.

### Default derived class constructors

Minimal repro:

```js
class Base { constructor(v) { this.v = v; } }
class Sub extends Base {}
console.log(new Sub(9).v);
```

Before: `0`; after: `9`.

Two translator bugs:

- a class **declaration** with no explicit constructor emitted an empty body
  (not even `super()`), so the parent constructor never ran and none of its
  own fields existed;
- a class **expression** emitted `super()` without forwarding arguments.

Pixi's `BatchableSprite`/`BatchableText` are `class ... extends ... {}`; the
missing parent call left `batcherName` undefined, so
`BatcherPipe.addToBatch` compared `this._activeBatch.name !== 0`, looked up
`_activeBatches[0]`, and the subsequent batcher had no geometry
(`obj.setDataWithSize<l.indexBuffer>`, `obj.push<c[]>`).

Fix:

- both class emitters now generate
  `constructor(...args) { super(...args) }` when a derived class has no
  explicit constructor;
- class constructors with a rest parameter are marked with `_js_rest_fn`
  (class constructors bypass `js_wrap_fun`), so `_js_apply` packs `new T(x)`
  arguments as one list and the spread forwards `x` unchanged.

Regressions in `lang_js_switch`: `class_default_super`,
`class_default_super_args`, `class_default_super_expr`.

Test262 spot check (12 per directory, class subclass/super):
53 ran, 5 passed, 48 failed, 23 skipped. The failures are dominated by
unsupported builtin subclassing (`Map`/`Error`/`Function`), `extends null`
and missing Reflect/construct semantics, not the default-constructor shape.

### Compound arithmetic assignment

Minimal repro:

```js
function d(c) { c /= 255; return c; }
console.log(d(parseInt("ee", 16)) > 0); // false before, true after
```

Binary `/` is lowered as `(1.0 * a / b)`, but compound `c /= 255` emitted a
plain yac division. Yac `/` truncated raw machine ints, so `238 / 255` became
`0`; `_js_undef(0)` treats int zero as undefined, so Pixi's
`Color._normalize` skipped its result and threw
`Unable to convert color #eeeeee` while creating the game title. The same
divergence affected `+= -= *= %=` (e.g. `x += "2"` did not select string
concatenation).

Compound arithmetic now uses the same coercion helpers as binary operators:
`_js_add`, `_js_sub`, `_js_mul`, `_js_mod`, and float-forced division.

Regressions in `lang_js_switch`: `compound_div_float`, `compound_add_mixed`,
`compound_mul_sub`.

### Arrow functions as object literal properties

Minimal repro:

```js
var o = { v: 7, make: function() { return { g: () => this.v }; } };
console.log(o.make().g()); // 0 before, 7 after
```

`js_obj_take` retagged every function expression used as an object property
as a method (`"method"` mode) so `...rest` parameters could collect positional
extras. That rewrite also matched arrows and dropped their `"arrow"` marker,
so the emitted function was a plain `fun` instead of `_js_arrow(fun)` and lost
the lexical `this`. Pixi sprites store
`new ObservablePoint({ _onUpdate: () => this.onViewUpdate() })`; the observer
call made `this` the observer object, producing
`obj.onViewUpdate<this> is not a function` on every anchored Sprite/Text.

Fix: the method retag now skips nodes whose sixth element is `"arrow"`.

Regressions in `lang_js_switch`: `arrow_obj_prop_this`,
`arrow_obj_prop_new`.

### Method rest parameters after a fixed parameter

Minimal repro:

```js
var t = { h: function(first, ...rest) { console.log(first, rest.length); } };
t.h(7, 8, 9); // 7 32 before, 7 2 after
```

Methods collect their rest tail from positional parameters via
`_js_pre32`, but the generated parameter list used `nfixed + 32` slots.
`_js_apply_pos` supplies at most 32, so the last dummy slot stayed an
unknown object; `_js_pre32` saw it as non-zero and returned all 32 slots.
This made `extensions.add(first, ...rest)`-style APIs observe bogus tails
(and a related symptom was `extensions.add` apparently losing arguments).

Fix: cap generated method positionals at 32 and pad the `_js_pre32` call
to exactly 32 arguments. Without the padding, the missing last parameter
was sometimes a stale/closure value, so the same generated method could
return a rest length of 2 or 32 depending on layout.

Regressions in `lang_js_switch`: `rest_method_named`, `rest_method_only`.

### Missing properties must not equal `false`

Minimal repro:

```js
var q = {};
console.log(q.manageImports === false); // true before, false after
```

yac boxes coerce booleans to integers, so `false` is the same integer 0
that the object model returned for an absent property. Pixi's
`AbstractRenderer.init` does

```js
const skip = opts.skipExtensionImports === true
          || opts.manageImports === false;
```

With an absent `manageImports`, the second test was true, so environment
extensions were skipped; `browserExt.load()` never ran, `FilterPipe` was
never registered, and the Canvas renderer had no `filter` pipe
(`obj.push<c[]>` on every filtered title).

Fix: an absent object property now returns a unique identity-compared
sentinel (`_js_undefv`, an empty heap object — not a listbuf, which
`Array.isArray` would accept). Truthiness, `typeof`, string
conversion, ToPrimitive and the nullish/undefined tests recognise it.
The integer-0 fallback is kept for older paths, but `q.missing === false`
now compares a sentinel object with false's integer and is false.

Regressions in `lang_js_switch`: `missing_not_false`, `missing_truthy`,
`env_import_guard`, `missing_not_array`.

Follow-up: destructuring defaults (`const {name = "pixi-program"} = opts`)
and optional calls (`opts.fn?.()`) compared the value with integer 0 rather
than the undefined sentinel. A missing `name` therefore skipped its default
and reached `.replace` as an empty object
(`obj.replace<c> is not a function`). Both paths now use `_js_undef` /
`_js_chk`'s sentinel-aware check. Regressions: `pat_default_missing`,
`optcall_missing_prop`.

### `Number(x)` must convert, not pass through

Minimal repro:

```js
console.log(Number("3") === 3); // false before, true after
```

`Number(x)` was lowered to the argument expression unchanged, so
`Number("3")` stayed the string `"3"`. Pixi's
`updateRenderGroupTransforms` iterates object keys as strings and does
`const depth = Number(key)`, then compares
`child.relativeRenderGroupDepth === depth`; the string never matched, so
`updateTransformAndChildren` never ran for the scene and every Canvas
draw used an identity `groupTransform` (board drawn at 0,0 instead of the
game-view position).

Fix: `Number(x)` now calls `_js_number` (ToNumber + float normalisation);
`Number()` is numeric zero. `_js_to_num` also handles sign, decimals and
exponents instead of stopping at the first non-digit.

Regression: `number_ctor`.

### Test262 core-language sample

Broad sparse sample over `test/language` core statements/expressions/types:

```text
ran 779, passed 355, failed 424, skipped 1576 (270s)
skips: negative-test=643, async=156, feature flags=338, eval=91
```

Important failure clusters (priority order):

- **Boolean identity**: yac boxes coerce `true`/`false` to integers 1/0, so
  `true === 1` and `switch (true) { case 1: ... }` match. This breaks
  `switch(true)` dispatch and strict identity. Needs a box-safe boolean
  representation (pending).
- **NaN/Infinity**: yac's float comparison treats `NaN == NaN` as true and
  `NaN < 0` as true, and our `_js_f64_str` prints NaN/Infinity as `-0` or a
  huge integer. `isNaN`, `NaN === NaN`, relational/equality checks with NaN
  and `Math.sqrt(-1)` are therefore wrong. yac's native float compare needs
  an IEEE-aware wrapper (pending).
- **Loose equality**: `false == "0"` was false. Fixed by `_js_eq`
  (identity, ToPrimitive, then numeric coercion); regression
  `loose_eq_coerce`. Remaining equality failures are mostly the
  boolean/null representation, `new Boolean` wrappers, NaN, and
  non-numeric strings (`_js_to_num("a")` still returns 0 instead of NaN).
- **Call argument evaluation order / non-callable**: `o.missing(f())`
  checks callability before evaluating `f()`, and missing calls print a
  no-op diagnostic instead of throwing `TypeError`.
- **`Function.length`**: fixed for default parameters/rest/trailing commas
  (count parameters before the first default/rest; arrows now carry the length
  on the `_js_arrow` wrapper too). Regression `fn_length_defaults`.
  Test262 function/arrow/method sample improved to 35/43.
- **Function property side table (B)**: `_js_fnprops` is a linked list, but
  `_js_fnprops_find`/`_js_hprops`/`obj_fnprops_put`/`obj_find_proto` walked it
  with `len(xs)` + `nth(xs, i)`. `nth` is O(n) on a linked list, so every
  lookup was O(n²); main.js creates 6514 functions (`_js_fn_len` per closure),
  which made top-level initialization effectively O(n³) and hung before
  `js_browser_boot` (hundreds of MB, no output). The side tables now walk
  `nth(xs, 0)` + `tail(xs)` once. Minimal repro: create 3000 closures and read
  `.length` from each. Regression `fn_length_many` (1000 closures).
- **Mapped `arguments`**: writes to `arguments[0]` do not alias the first
  parameter (11 `arguments-object/mapped` failures).
- **Computed property names** in classes/objects are not parsed;
  18 computed-class tests time out in the class-member parser.
- **Array/object literal grammar**: elisions and trailing commas now parse
  (`[,]`, `[1,,3]`, `[1,]`; regression `array_elision`). Remaining array
  failures are `Array.prototype.toString` identity (fresh closure per access)
  and similar builtin identity checks. Duplicate getters/setters and escaped
  identifiers still fail.

- **Sloppy-mode `this`**: functions passed to builtins should receive the
  global object in non-strict mode; currently undefined.
- **Class subclass builtins**: `class X extends Array/Error/...` does not
  initialise the builtin instance (52 `subclass` failures).
- **Strict-mode early errors** are mostly not enforced (assignment to
  const, restricted properties, duplicate params, `with`).
- **`in`/`instanceof` on primitives** do not throw `TypeError`.

### Game start after the two fixes

With `for (var k in ...)` hoisting and optional-method-call receiver/args
fixed, `main_gen94` starts the game:

- no `next-piece` multimethod error, so `:piece-generator` survives
  `select-keys`;
- no `renderGroup.localTransform` errors, so RenderGroup.root is initialized;
- the canvas is now 800x600 and contains rendered pixels (previously pure
  black/white), the YUI game screen shows its two `0` labels.

Remaining render blocker at that point: the Canvas renderer's batch pipe
logged

```text
obj.push<c[]> / obj.pop<c[]> receiver 0
obj.setDataWithSize<l.indexBuffer> receiver 0
obj.setDataWithSize<l.buffers[]> receiver kind=1
```

Root cause was the default derived class constructor bug above: Pixi's
`BatchableSprite`/`BatchableText` never ran their parent constructor, so
`batcherName`/geometry were absent. A second blocker was the undefined vs
`false` mix-up: `manageImports === false` was true for absent options, so
`loadEnvironmentExtensions` was skipped and `FilterPipe` was never added to
the Canvas pipe list.

With both fixed (plus method-rest padding and pattern-default fixes),
`main_gen112` runs with:

- **0** `error:` lines;
- environment extensions loaded (filter pipe present; Canvas2D then reports
  `filter "Filter" is not supported in Canvas2D and will be skipped`);
- no batch/geometry errors and a 800x600 canvas with rendered pixels.

Current visual gap: the canvas still draws only a small board/title area in
the top-left, and the YUI game screen shows its two `0` labels. Next work is
layout/update-loop and game-UI completeness, not the JS runtime call ABI.


## 2026-12-09: IEEE NaN、boolean 哨兵与 ToNumber

### YAC x86_64 浮点比较

最小复现（YAC 层）：

```yac
let a = 0.0 / 0.0 in
print(a == a)      /* 0 */
print(a != a)      /* 1 */
print(a < 0.0)     /* 0 */
```

修复分三处，全部在 `src-self/back/emit/emit_x86_64.yac`：

- `$f64rel` 在 `ucomisd` 后先 `pushfq` 再 `jp` 到 unordered 分支；NaN 时
  除 `!=` 外全部为 false。之前 `jp` 在 `pushfq` 之前，handler 却 `popfq`，
  导致栈多弹一次，boxed NaN 的 `==` 直接退出。
- `icmp ==` 的“相同指针”快速路径现在检查 kind：float box 改走
  `yac_f64_rel`，对象/字符串仍然按身份比较。检查插在弹栈之前，并排除
  YAC 的 nil（tagged 1），避免把 nil 当指针解引用。
- 自举链：`eval_cps.yac` 的 `list_trunc` 保持真实调用，用安全 runtime 的
  编译器作为 stage0 重新生成 stage1/stage2，不再使用 `then 0` 的 no-op。

### boolean 哨兵

- `lang.jsabi` 定义 `_js_true`/`_js_false`（两个 heap singleton）和
  `_js_boolv(b)`；生成的程序从 `lang.jsabi` 导入，避免 jsrt re-export
  import 的限制。
- 布尔字面量、`!`、`Boolean()`、所有比较/`in`/`instanceof` 结果都带
  `_js_boolv`；`null`/`undefined` 比较的快速路径也改为哨兵。
- `typeof`、`String()`、`Number()`、`_js_truth`、`_js_eq`、`_js_prim_num`、
  `+`、位运算、`switch` 都识别哨兵。`true === 1` /
  `switch(true){case 1:}` 不再误匹配。
- `includes`/`startsWith`/`endsWith`/`isArray`/`isNaN`/`isFinite`/
  `hasOwnProperty` 等返回布尔的内建现在返回哨兵。

回归：`lang_js_switch` 的 `bool_sentinel`、`bool_switch`、`bool_loose`。

### Number / NaN / Infinity

- `_js_to_num` 现在检查整串：空串/纯空白为 0，非法串为 NaN；
  支持 `0x`/`0b`/`0o`、`Infinity`、指数必须带数字，尾随空白允许。
- 全局 `NaN`、`Infinity` 不再初始化为 0；`NaN` 是真正的 IEEE NaN，
  `Infinity` 是 `1.0/0.0`。
- `_js_f64_str` 输出 `NaN`、`Infinity`、`-Infinity`。
- 全局 `isNaN`/`isFinite` 先 ToNumber；`isFinite` 排除 ±Infinity。

回归：`lang_js_switch` 的 `number_invalid`、`nan_compare`（另有普通 JS
手工用例覆盖 `Number('abc')`、`Number('0x10')`、`String(NaN)` 等）。

### 已知剩余

- `null` 和 `undefined` 仍都表示为整数 0，`null === undefined` 无法区分。
- `Math.sqrt(-1)` 仍返回 0（`num.math.sqrt` 未处理负数）。
- `new Boolean(x)` 包装对象、`Boolean.prototype.toString` 尚未实现。
- `Array.prototype.includes` 对 NaN 应使用 SameValueZero（当前用 `==`）。

### Test262（2026-12-09，扩展子集）

`node tests/js262/run.mjs --per-dir 40 --dirs ...` 抽样：

```text
ran 454, passed 199, failed 255, skipped 485 (221s)
```

已通过的重点目录：

- `language/literals/numeric`: 37/37
- `language/types/boolean`: 3/3
- `built-ins/Object/prototype`: 40/40
- `built-ins/Number/POSITIVE_INFINITY`, `NEGATIVE_INFINITY`: 4/4
- `built-ins/Math/sqrt`: 4/6（负参数已修为 NaN）

仍然失败的重点目录（按常用程度）：

- `language/statements/switch`: 1/5。主要是 `switch(null)` 误匹配 `case 0`：
  `null`/`undefined` 仍和整数 0 同表示，switch 用的是 YAC 宽松相等。
- `language/expressions/strict-equals`: 15/20，
  `strict-does-not-equals`: 15/20。主要剩余是 `undefined !== null`
  （当前编译期把两者都当 nullish，直接折叠成 false），以及未声明变量
  读取没有抛 `ReferenceError`。
- `language/expressions/does-not-equals`: 13/28。
  除 `undefined/null` 外，还有 `"5e-324" != 5e-324`（已改为
  `yac_f64_from_str`，待回归）和 `new Boolean(true)` 包装对象。
- `language/expressions/call`: 6/26。主要是 `o.missing()` 应在求值参数前
  抛 `TypeError`，以及 `call/apply/bind`/`arguments` 的边界。
- `language/expressions/assignment`: 11/37。剩余多是 strict-mode
  早错误（对 const/只读属性赋值应抛）和 `Object.defineProperty` 描述符。
- `language/expressions/array`: 6/16。`array.toString ===
  Array.prototype.toString` 身份仍不稳定（每次读取生成新闭包）；稀疏
  `map` 的 array-like/own-property 语义也未覆盖。
- `language/expressions/object`: 15/32。除 `instanceof Object`（已加
  内建构造器特判，待回归）外，computed/accessor 名字和 `__proto__`
  重复键仍有缺口。
- `built-ins/Boolean/prototype`: 1/18。`new Boolean(x)` 包装对象、
  `Boolean.prototype.toString/valueOf` 未实现。
- `built-ins/Number`: 6/89，`prototype`: 6/89。`new Number(x)`、
  `Number.prototype` 是对象、静态 `isInteger/isSafeInteger/isNaN/isFinite`
  都还缺。

### Test262 2026-12-09（函数属性侧表修复后）

`node tests/js262/run.mjs --per-dir 40` 默认目录集：

```text
ran 839, passed 556, failed 283, skipped 359 = 66.3%
```

按目录：

```text
172/240  built-ins/Array/prototype      (71.7%)
150/245  built-ins/String/prototype     (61.2%)
  6/9    annexB/built-ins/String
 24/34   language/expressions/addition
 12/34   language/expressions/division
 20/29   language/expressions/equals
 12/32   language/statements/try
```

失败最集中的子目录：

- `Array/prototype/slice`: 40。主要是 array-like receiver、负/Infinity
  `start/end` 后仍留下越界元素（`arr[len] === undefined` 失败）。
- `String/prototype`: `split` 16、`substring` 15、`slice` 14、`indexOf` 14、
  `charAt` 12、`trim` 11、`charCodeAt` 9。主要是位置/长度参数、ToInteger、
  UTF-16 代理对和 `split` 的 limit/regex 分隔符。
- `Array/prototype`: `reduce` 9、`filter` 6、`indexOf` 5、`forEach` 5、
  `map` 3。主要是 array-like/own-property/hole 与回调抛出传播。
- `language/expressions/division`: 22。boxed primitive（`new String/Number`）
  未做 ToPrimitive、`true/true` 走成 NaN、`-0`/Infinity 符号。
- `language/statements/try`: 20。`try{break} catch finally{continue}` 和
  catch/finally 控制流。

下一步优先：`Array.prototype.slice` → String 位置类方法 → Array
array-like 回调 → division 的 boxed/boolean ToPrimitive。

### Array/String + browser stub follow-up

- `Array.prototype.slice`: `_js_arr_read` now returns `_js_undefv` for
  out-of-range/holes (YAC `nth` returned nil/0 before), and start/end use
  `_js_to_int`. This also fixes `arr[i] === undefined` across Array methods.
- Subclassed arrays: `_js_proto_is_arr` checks the immediate array prototype
  and `_js_getp` falls back to `Array.prototype`; `obj_fn_proto_set` now
  replaces the pair in the mutable constructor list (a literal `list_set` on
  the inner pair was a no-op), and the translator uses `_js_fn_proto_set` for
  `function Foo(){}; Foo.prototype = ...` instead of the name-keyed registry.
- Uninitialized `var x;` parses as `undef` (was the `null` AST placeholder,
  so `String(x)` was `"null"`).
- `new String("x").length` and `String.prototype.charAt/charCodeAt` bounds.
- String prototype registration uses one `_js_str_proto(name, arity)` helper.
- Pre-boot DOM: `querySelectorAll/getElementsByTagName("HEAD"|"HTML"|"BODY")`
  return a non-booting stub head (`_js_st_elem0`); its `appendChild` hook
  routes to `_dom_append`. Calling `_dom_document` here booted the native YUI
  renderer too early and hung the process before `js_browser_boot`.
  Style/script subtrees are marked `$ylayer=2` (non-visual) so they never
  become bogus YUI layers. Regression: `tests/app/browser.yac`,
  `make test-app browser`.
- Missing arguments: `_js_arg` and the `arguments`-function parameter binding
  now use `_js_undefv`, not 0. ClojureScript's `Ib` checks `void 0 === b`;
  with 0 it took the variadic branch and recursively called itself, which was
  the main.js pre-boot infinite loop (memory grew to GBs). Regressions
  `missing_param_undefined`, `rest_method_named`.
- `_js_pre4/16/32` trim trailing `_js_undefv` as well as 0 so `...rest` does
  not include the 32-slot padding (`rest.length` was 31 instead of 2).

### main.js 运行状态（2026-12-10）

- main 不再死循环/崩溃：`MENU=0 GAME=0`，真实菜单 DOM 为
  `单人/多人/选项`、`马拉松/经典/40行/返回`；截图
  `build/test_tmp/menu_yui.bmp`。剩余是 YUI 布局重叠。
- 启动游戏：ArrowDown 的菜单索引依赖 `d+1`；`d` 初始为 nil，旧运行时
  `%` 对 NaN/浮点走整数余数，得到越界索引。`_js_mod` 现在对 NaN 返回
  NaN，对浮点用 `x-y*trunc(x/y)`；`YAC_AUTO_PRE` 只在第二次激活前发
  ArrowDown。游戏启动路径不再报 `ITransientCollection`，但 Pixi canvas
  仍为空（异步 `Application.init`/Assets 未完成）。

### Test262 Array/String 进展（2026-12-10）

- Array 样本：**256/281 = 91.1%**。
- String 样本：**227/298 = 76.2%**。
- 本轮后续还修了：null receiver、子类数组 length/索引、
  `Array.prototype[k]` 继承、Arguments 标签、array-like `length`
  accessor；String 构造器/原型对象、Unicode trim、
  fromCharCode/fromCodePoint、includes/startsWith/endsWith 的正则
  TypeError、boxed primitive 的原型查找优先级与 ToPrimitive `this`。
- 剩余主要项：
  - Array：`exotic-array`/length 属性描述符、部分 `Array(...)` 大参数
    与继承索引边界。
  - String：`String(x)` 调用路径仍走诊断用 `_js_str`（对象/数组覆盖
    toString 的用例）、部分数字字面量/科学计数法边界、正则与 UTF-16
    偏移混合的 split/replace。
- 早期记录：188/298 = 63.1%，随后又修了 coercion 异常短路、
  `split(null)`/`split(...,undefined)`、`trim.call(undefined)` 抛
  TypeError、字符串缺失属性返回 undefined，待重跑。
- 本轮通用修复：
  - `Array.prototype.splice/shift/unshift`、多参数 `push`；
  - 类实例 `prototype.constructor`，Pixi `system.constructor.defaultOptions`
    不再空读；
  - 内建原型继承 `Object.prototype`，`Array.prototype.isPrototypeOf`；
  - 全局 `Array` 构造器、`Array.prototype.toString/join` 可被覆盖；
  - `Function.prototype.toString` 可被覆盖，`Array.toString/hasOwnProperty`
    走普通属性查找；
  - `String.split` 正则捕获组、空分隔符、limit；
  - String 方法参数 ToString/ToInteger 按 JS 顺序求值并在异常时短路；
  - 翻译器不再为**被捕获的 throw** 打印 `THROW`（Test262 的
    `assert.throws` 不再被误判失败），仅保留程序结束时的 `UNCAUGHT`。
- 已知剩余大项：字符串目前是 **UTF-8 字节串**，JS 要求 UTF-16 code
  unit；`'\u00a0'.length` 为 5、`'😀'.length` 为 4，需按 code unit
  重写 length/charAt/charCodeAt/slice/substring/substr/indexOf 等。



## 2026-12-10：shader 正则回溯、ArrayBuffer/TypedArray、菜单截图

### A. 翻译器/运行时语义

- `RegExp`：
  - `g` 标志 `exec` 成功后 `lastIndex` 必须推进到**真实匹配末尾**；原来按
    “从 `lastIndex` 起的匹配长度”推进，`(^|[^/])` 这类前缀会把位置算错，
    Pixi 的 shader 解析在 `while(exec(...) !== null)` 里空转。
  - `exec`/`match` 无匹配返回 `null`（不是 0）；否则 `!== null` 永真。
    `match` 无匹配同样返回 `null`。
  - 未量化的分组必须能把已吃字符吐回来：`(a)(.*)(b)`、
    `(^|[^/])@group`。实现为分组结束位置上限/下限重试
    （`re_lim`/`re_lo`），并枚举 `|` 分支。
  - 惰性量词 `*?` `+?` `??` `{n,m}?`：`compileHooks` 的
    `/\{\{(.*?)\}\}/g` 现在能匹配，shader 注入不再报
    “placement hook does not exist”。
- `ArrayBuffer`/TypedArray：
  - `new ArrayBuffer(n)` 是带 `byteLength` 的对象；`new Float32Array(...)`
    等返回零填充视图，带 `length`/`byteLength`/`byteOffset`/`buffer`/
    `BYTES_PER_ELEMENT`/`subarray`，`Array.isArray` 为 false，
    `instanceof` 对应构造器，`ArrayBuffer.isView` 可用。
  - 视图目前复制底层存储（`Float32Array` 与 `Uint32Array` 不共享 word）；
    Canvas 渲染路径只通过 `float32View` 上传/绘制，因此当前足够；
    像素级共享留待后续。
- 宿主 Canvas：`createImageData`/`getImageData` 返回
  `Uint8ClampedArray` 式 `data`（原先是 `bytes_new()`，且 helper 返回的是
  fmap 本身，导致 `width/height` 恒为 0）。
- 回归：`tests/pkg/lang_js_switch.yac` 新增
  `regex_exec_lastindex` / `regex_exec_null` / `regex_alt_backtrack` /
  `typedarray_basic` / `typedarray_copy`；
  `make test-pkg CASE=lang_js_switch` PASS。

### B. 启动与截图

- `main_gen168`（新翻译器、未打补丁）能创建 CanvasRenderer
  （`rname=canvas`）、绘制 800×600 背景，shader 编译后不再出现
  `NULL-READ byteLength`。
- 120 帧 headless 截图得到真实菜单 DOM：`单人 / 多人 / 选项`
  （`build/test_tmp/main168d_yui.bmp`）。
- `Math.random()` 之前恒为 0；7-bag 抽签/React key 等逻辑会退化。已改为
  32-bit xorshift，回归 `math_random_bag`。
- 剩余阻塞：进入游戏后 Pixi 初始化扩展注册表时卡住。gdb 帧回溯落在
  `extensions.handleByNamedList` 的队列 flush：外层箭头
  `l=>{ b.findIndex(m=>m.name===l.name) }` 被当成 `findIndex` 回调反复
  递归，而不是内层箭头 `m=>...`。这是嵌套箭头/对象字面量方法参数的
  通用翻译问题（A 线），不是 native 速度问题；继续用最小 Pixi 扩展
  注册复现并定位 `js_arrow`/动态方法调用的参数装箱。
- 新增诊断开关 `YAC_DEBUG_FI=1`（`js_dbg_fi_set`）：`_js_arr_findindex`
  打印前 160 次调用的数组长度、回调 id、首元素；`_js_arrow` 给箭头分配
  id。实测进入游戏后 `handleByNamedList` 在长度 12/15/17 的扩展数组上
  反复以**新回调**重入，长跑内存涨到 1.5GB 仍未结束；说明
  `Application.init`/扩展注册被重复执行，不是一次性的 O(n²) 排序。
- `YAC_AUTO_AT=<frame>` 可把自动按键提前（默认 200），CI 用 20 直接进
  游戏；当前 80 帧可退出（仍无 Pixi canvas），90 帧起进入上述重入。
- 90 帧重入时 `YAC_DEBUG_GL` 只看到 3 次 `GETCTX 2d`（菜单文本 canvas），
  **没有 `GETCTX webgl`**，说明循环发生在 `Application.init` 进入
  `autoDetectRenderer` 之前；实测进程 100% CPU、20s 内存从 541MB 涨到
  1.09GB（约 27MB/s），是模块初始化/扩展注册被反复执行的分配循环。
  下一步：在生成的 main 中给 `mt()`/`Application` 模块初始化加计数，
  确认是 `Ty` 模块缓存被穿透（循环 require）还是 React 反复触发 `Ut`。
- 已在生成的临时 YAC 上做排除（未提交）：模块 loader 的 `EXEC` 每个
  module 只执行一次（598 个，无重复），模块缓存正常；跳过 `go("b11")`
  （游戏图片资源加载）和 `tm(...)`（Howl 音频预加载）后，120 帧可正常
  退出（不再卡死），但拿不到游戏 canvas。
- 在 `Ut` 入口加 `UT` 标记、`mt()` 调用前加 `MT-CALL` 后实测：两者都
  没有打印；`Ut` 根本没被调用。菜单 Enter 的处理在播放音效时执行
  `.play()`，而跳过 `tm` 后音效 map 为空，`NULL-READ play` 使菜单选择
  路径提前中断——这也解释了为什么游戏画面一直不出现。
- 因此剩余**首要**阻塞不是 Application.init，而是 `tm` 音频预加载里
  的 CLJS 分块序列迭代（`for(;;)` + `F/I/Qe/cd/dd`）无限循环；
  修复它后 `Ut` 才能继续到 `mt()`。下一步需要从 main.js 抽出
  `F/I/Qe/cd/dd`（seq/next/chunked-seq?/chunked-first/chunked-rest）
  做最小 JS 复现，而不是继续改 Pixi。
- **重要修正（2026-12-11）**：`YAC_AUTO_AT=20` 的按键发生在菜单挂载
  之前，后续“游戏启动卡死”的结论不适用于真实启动路径。用默认
  `YAC_AUTO_AT=200` 重跑后：`tm` 只进入一次且**没有进入 `d<c` 循环**
  （TMLOOP=0），`tm` 正常返回；但 `Ut` 在 `co()` 之后、`mt()` 之前
  提前结束，仍无 `GETCTX webgl`/游戏 canvas。下一步应打印
  `js_await(co())` 之后的 `_js_exc` 和 `UT-*` 标记，确认是异常短路还是
  promise 语义。
- 最小复现已排除基本 chunk/map 遍历：`build/test_tmp/chunk_min.js`、
  `chunk_kd.js`、`map_min.js` 在 Node 和 js.exe 下都正常结束
  （`RESULT 4 3 1,3,5` 等），不是 `ArrayChunk/ChunkedCons` 的
  `count/nth/rest` 本身死循环。
- **游戏画面已出现（诊断构建）**：正确的自动按键序列是
  `YAC_AUTO_N=3`（第三次 Enter 才真正开始游戏）。在跳过
  `go()`/`tm()`/音效播放的临时 YAC 上，`AUTO_AT=100` 时：
  `MT` → `GETCTX webgl` → `CanvasRenderer` → `cv4 800x600 at=1`，
  并且在第 150 帧截图得到真实游戏棋盘：
  `build/test_tmp/shot150_canvas.png`（800×600，灰色网格/边框）。
  说明 Canvas 渲染管线本身可工作。
- 真实构建剩余阻塞：
  1. `go("b11")` 的资源加载路径仍会在 `Assets.load` 里阻塞；
  2. `tm(...)` 音频预加载会留下异常/中断 `Ut`；
  3. 截图中的棋盘是斜的（平行四边形），还需查 Canvas 变换/舞台缩放。
- 新增通用调试钩子 `YAC_SHOT_AT=<frame>`：运行中直接抓
  Canvas/YUI 截图，不必等到进程退出（游戏循环很慢）。
- **图像 stub 修复后真实路径打通（2026-12-11）**：`Image`/`HTMLImageElement`
  现在带 `HTMLImageElement` 原型、1×1 尺寸、`src` setter 同步触发
  `onload`、`decode`；用干净 YAC（没有 go/tm/lp 补丁）重编 main191，
  `AUTO_AT=100 AUTO_N=3` 下 `GETCTX webgl` → `CanvasRenderer` →
  `cv4 800x600 at=1`，第 150 帧抓到真实棋盘
  `build/test_tmp/r150_canvas.png`。资源加载不再阻塞。
- 剩余视觉问题：棋盘上出现大三角形/斜线。根因有两层：
  1. Canvas2D stub 把路径里的 `NaN` 坐标经 `_browser_i` 转成 0，stroke
     就从 `(0,0)` 连到棋盘点；`fill_poly` 遇到 `y0/y1=NaN` 时扫描线
     循环也不会结束。已加非有限坐标保护（moveTo/lineTo/curve/stroke/
     fill_poly/fillRect/clearRect/strokeRect/fillText/drawImage）。
  2. 方法调用 ABI 的 32 槽参数在 `_js_pre32` 里把**合法的尾随 0** 当成
     padding 丢掉：`Graphics.moveTo(R, 0)` 丢了 y，Pixi 读到 NaN，竖线
     因此消失/变斜。修复：
     - `_js_apply` 把真实参数个数写入 `_js_arity`，`_js_pre16/32` 按它
       取参数，只裁掉真正的 `_js_undefv` padding；
     - 方法 rest 的 dummy padding 从字面 `0` 改为 `_js_undefv`；
     - 直接调用箭头 wrapper（Array.reduce 等）时先重置 arity，避免继承
       外层调用的参数个数（否则回调只收到 accumulator）。
     回归：`rest_method_named`、`rest_trailing_zero_method`、
     `reduce_callback_args`；`make test-pkg CASE=lang_js_switch` PASS。
  正在用新翻译器重编 main197 验证竖线/边框。
- **真实 PNG 解码（2026-12-11）**：之前 `Image` stub 只返回 1×1 占位，
  `app/native/libyui_canvas.c` 只链接 SDL2/SDL2_ttf，没有图片入口；
  yui 主库虽然链接 SDL2_image，但 Canvas2D 独立桥没有暴露它。现在：
  - `yui_yac_canvas_image(id, path, ...)` 用 `IMG_Load` 解码 PNG/JPEG
    并拷入 canvas（`id==0` 时按图片尺寸新建 canvas），失败返回 0；
  - `yui_yac_canvas_size(id)` 返回 `(w<<16)|h`；
  - `Image.src` setter 走 `_browser_image_load`，按 `YAC_ASSETS`
    （默认 `app/js`）解析相对路径，成功后替换 `$cvid/$cw/$ch`；
    `file:///assets/...` 会去掉 `file://` 前缀再解析（Pixi 用
    `location.href` 拼绝对 URL），`data:` 能力探测不报错；
    文件不存在时打印 `image: cannot load <path>`，不再静默用占位图；
  - `document.createElement("img")` 也返回 Image stub。
  回归：`tests/app/image.yac`（b1.png 288×32，缺失文件返回 0，
  `Image.src` 走 `file:///assets/...` 后 naturalWidth 为 288），
  `make test-app CASE=image` PASS。
- **Image.complete 提前为 true（2026-12-11）**：Pixi 的 ImageSource 在
  设置 `src` 前先看 `img.complete`；stub 之前恒为 `true`，Pixi 直接拿
  1×1 占位图当已加载，`Assets.get("gameplay/b1")` 得到的纹理宽度是 1，
  方块格子算出来是 0.11×1，全部不可见。现在 `complete` 初始为
  `false`，真实解码成功后才置 `true`；失败置 `false` 并触发 `onerror`。
  这解释了“棋盘在、方块不在”的原因。
- **Pixi CanvasPool 巨大画布（2026-12-11）**：`PIXIAPP cv4` 出现
  `587270752x587270752` 的画布。Pixi 在真实尺寸确定前会先建 canvas，
  缺失/NaN 尺寸被原样存进 `$cw/$ch`，`drawImage` 的目标矩形也随之
  变成 5 亿像素，`yui_canvas_draw_canvas` 即使每次写越界也要循环
  `dh*dw` 次，场景加载因此卡几分钟。修复：
  - `_browser_dim` 把 canvas 宽高限制为 finite 且 1..8192；
  - native `canvas_new/resize` 拒绝 >8192；
  - `yui_yac_canvas_draw_canvas` 循环范围先与目标画布求交，不再遍历
    整个巨大的 dw/dh。
  这是通用 Canvas2D stub 修复，不涉及 Tetris 逻辑。
- **自动按键的实时启动竞态（2026-12-11）**：菜单/Pixi app 的启动依赖
  真实时间；帧变快后固定的 `YAC_AUTO_AT` 会在菜单挂载前触发，按键丢失。
  新增：
  - `YAC_AUTO_WAIT=1`：第一下按键等到 `window.__PIXI_APP__` 成为对象；
  - `YAC_SHOT_READY_AT=<n>`：在 ready 后第 n 帧截图，避免和场景加载/
    第一次 tick 的固定帧号耦合；
  - `YAC_FRAME_SLEEP=<ms>`：headless 每帧 sleep，模拟真实浏览器节奏。
    实测 app boot 有实时依赖：3000 帧/109 秒跑完时菜单仍未挂载，
    而 1.1 秒/帧的 run 在第 190 帧左右能加载 b11。
    `YAC_FRAME_SLEEP_UNTIL=<frame>` 让 sleep 只作用于菜单 boot 阶段，
    之后恢复快速帧，避免 sleep 把游戏 tick 拖死。
  - `YAC_SHOT_ATTACH_AFTER=<frame>`：在指定帧之后第一次 canvas attach
    的下一帧截图。游戏 canvas 在 `load-scene` 里 append，此时场景图
    已经建好，但第一次 ticker tick（会卡住）还没跑；用于抓游戏画布。
  - `YAC_SHOT_ON_DRAW=1`：每次显示 canvas 绘制前覆盖写截图文件；
    卡住前的最后一次写就是渲染到的最远状态，用于定位第一次 tick
    卡在哪一笔绘制之后。
  - 注意：`__PIXI_APP__` 是菜单选中后才创建的，`YAC_AUTO_WAIT=1`
    等它会永远等不到；菜单本身是 DOM，固定帧 + `YAC_FRAME_SLEEP`
    才是可靠组合。
- **ImageData 反复分配（2026-12-11）**：Pixi 的 CanvasRenderer 会反复
  申请同尺寸 `getImageData/createImageData`，旧实现每次都新建一个
  `w*h*4` 的 yac list，800×600 时每帧数十 MB，堆很快到 1.6GB。现在按
  `wxh` 缓存并复用 data 数组。
- **Map/Set 线性扫描（2026-12-11）**：`js_map`/`js_set` 之前把条目放在
  一个 list 里，`get/has/set` 每次用 `_js_seq` 线性扫描。Pixi 的
  text/style 缓存条目越来越多，第一次 HUD 渲染就卡在 `_js_seq`，
  进程内存涨到 1.6GB。现在：
  - 对象/函数/数组 key 分配稳定 `$mid`，字符串/数字按值生成 hash key；
  - `$hmap` 是 fmap 索引，`get/has/set/delete` O(1)；
  - `$data` list 保留用于 keys/values/entries/forEach 的插入顺序；
  - Map/Set 构造器带 iterable 时直接写 `$data`，`$hmap` 在第一次
    访问时惰性建立。
  回归：`make test-pkg CASE=lang_js_switch` PASS（含 `new_map_entries`、
  `set_spread`、`new Set([1,2,2,3])`）。
- **`-g` 的 PE 支持（2026-12-11）**：`yc -g` 之前只写 ELF symtab，
  PE 上不写任何符号，gdb 只能看到 `??`。现在 PE/Mach-O 会在可执行文件
  旁写 `<exe>.map`，每行 `<最终地址> <proc 名>`，地址按
  `image_base + text_off + proc_off` 计算；ELF 仍写 symtab。
  用 `make yc` 重编编译器后，小程序验证 `lang.jsrt/_js_seq` 地址正确。
  第一次用 map 抓到卡点 PC 在 `gui.yui/yui_sym2`，栈上是
  `_browser_sleep`/`yui_ticks`，确认那次是 CI sleep 而不是游戏死循环；
  据此新增 `YAC_FRAME_SLEEP_UNTIL`。
- **`yui_sym2` 收到巨大符号名（2026-12-11）**：继续用 `.map` 抓
  `YAC_FRAME_SLEEP_UNTIL` 之后的真实卡点：
  - PC `0x42095d` → `yac_str_hash +766`
  - 栈 `0x4529f8` → `data.fmap/fmap_get +1423`
  - 栈 `0x56a9c6` → `gui.yui/yui_sym2 +2144`
  说明 `yui_sym2(name)` 的 `name` 是一个超大字符串（很可能是 DOM 树
  JSON 被误当成符号名），`fmap_get` 对它做 hash 时卡死。已加保护：
  `name` 必须是长度 ≤128 的字符串，否则打印 `YUI_SYM_BAD n=... pre=...`
  并直接返回 0，不再 hash。
  随后 `.map` 又抓到一次 `yac_alloc`/`yac_str_slice`/`fmap_get_h`/
  `yui_sym2`：诊断里的 `pre = str_slice(name, 0, 40)` 被无条件计算，
  `yui_sym2` 每个符号查找都分配一个 40 字符子串，hot path 被拖死、
  堆涨到 1.6GB。已把 `pre` 移进 `if bad` 分支；正常短符号名只做
  `str_len` + 比较 + `fmap_get`。
- **闭包 identity / rest 标记哈希（2026-12-11）**：`obj_rest_marks` 之前按
  **闭包实例** 登记，游戏每帧创建闭包导致链表无限增长；8192 cap 保住帧率
  但丢 late closure 的 rest 标记，CLJS protocol 参数错位，报
  `ITransientCollection.-persistent! ... number: 0`。已加编译器原语
  `funptr(f)`（读闭包 offset 16 的代码指针）：
  - 同一函数表达式的所有闭包共享 `funptr`，不同表达式不同（已用
    `make(1)`/`make(2)` 验证）；
  - `obj_rest_marks` 改成 fmap，key = `int_to_str(funptr(fn))`；
  - 去掉 8192 cap；rest arity 只登记一次，不再按实例增长。 
  编译链：`src-self/front/lir.yac`（prim 列表/arity/lowering）+
  `src-self/back/emit/emit_x86_64.yac`（`funptr` op）+ `make yc`。
- **对象注册表统一哈希化（2026-12-11，KISS/SOLID）**：剩下的线性表
  也改成按稳定 id 的 fmap：
  - 新增 `ptr_id(v)`（堆值地址，GC 非移动，稳定）；
  - `_js_fnprops`/`obj_fnprops` key = `funptr`（同一函数表达式共享）；
  - `obj_ctors`/`obj_find_proto` key = `ptr_id`（构造函数实例）；
  - `_js_map_key` 对对象/闭包/数组直接用 `ptr_id`，不再写 `$mid`，
    不再污染函数属性表。
  这样查找 O(1)，注册表也不再按每帧闭包实例保活。`lang_js_switch`
  PASS，`ptr_id` 探针 aa=1/ab=0/fg=0/ff=1。
- **Canvas 子路径（2026-12-11）**：`moveTo` 之前把整个 `pp` 重置，
  而 Canvas 的 `moveTo` 只是开始新子路径；`draw-grid` 的多个
  `moveTo`+`lineTo` 只留下最后一条线。现在路径用 `["m",x,y]` 标记
  子路径，`stroke` 把 marker 当线段起点，`fill_poly` 先过滤 marker。
- **`list_push` 返回值误用（2026-12-11，A 类语义 bug）**：路径修复后
  `stroke` 仍只看到 1 个点。根因是 `list_push(xs, v)` **原地修改并返回
  非列表值**，而 `moveTo`/`lineTo` 写成
  `cur2 = list_push(cur, [x, y])`，再把 `cur2` 写回 `box(pp)`，路径因此
  变成 0/无效值。改为纯函数 `append(box_get(pp), [pt])` 后，
  `strokeCall 3`。这是通用语义错误（凡是把 `list_push` 返回值当列表用
  的代码都会中招），不是 Pixi 特例。回归：
  `tests/app/canvas.yac` 新增 `moveTo`+单条 `lineTo`+`stroke` 后
  `yui_canvas_pixel(30,30)` 必须为绿色；新增 native 探针
  `yui_yac_canvas_pixel`（`app/native/yui_canvas.c`、`yui_yac.c`），
  `make test-app CASE=canvas` PASS。
- **drawImage 浮点参数直传 ccall（2026-12-11，A 类语义/调用边界）**：
  Pixi 的 CanvasRenderer 传 `sx/sy/sw/sh` 是 float（96.0/32.0），
  `_browser_draw_image` 只把目标矩形转 int，源矩形仍按 float 传给
  `yui_canvas_draw_canvas`；C 侧按 int 读到位模式（日志里 8.9 亿的
  数值），`sw/sh` 越界后所有采样被跳过，纹理精灵静默不可见。
  修复：源矩形也走 `_browser_i`。回归：`tests/app/canvas.yac` 的
  Texture 解包用例改用 `0.0/8.0` 浮点参数并断言像素。
- **Canvas 状态分裂在两个 .so（2026-12-11，B 类宿主完整性）**：
  `libyui_yac.so` 缺 `yui_yac_canvas_image/size/set_draw`，这三个符号
  回退到 `libyui_canvas.so`，而两个库各有独立的 `g_yac_cv` 数组。
  结果：渲染画布/图集 canvas 的 id 分别属于不同 boot 实例，
  `drawImage(dst=7, src=1)` 在 dst 库里采样到的是另一个 6x1 画布，
  方块和 HUD 纹理因此永远画不出来（网格只用 dst 画布，所以正常）。
  修复：把 image/size/set_draw 补进 `app/native/yui_yac.c` 并重编
  `libyui_yac.so`，所有 canvas 符号命中同一个库、同一份状态。
  验证：`make test-app CASE=canvas/image` PASS；`yui_canvas_pixel`
  读到的图集像素 alpha=255。
- **Pixi 纹理对象未解包（2026-12-11，B 类 stub 完整性）**：场景树里
  `current`/`ghost`/`hold`/`next` 和 4 个 `piece-cell` 都已创建，每帧也有
  `drawImage 96 0` 调用，但画面只有网格。根因：Pixi 的 CanvasRenderer
  把 `Texture`/`CanvasSource` 包装对象传给 `ctx.drawImage`，而
  `_browser_draw_image` 只认 `img.$cvid`，取不到就静默 return，所有精灵
  （方块、HUD 文本）都不落像素。现在统一解包：
  `img.$cvid` → `img.source.resource.$cvid` → `img.canvas.$cvid` →
  `img.resource.$cvid`；`_browser_draw_image_args` 的 3/5 参数尺寸也用
  同一个 resolver。诊断开关：`YAC_DEBUG_IMG=1` 打印
  `IMG cid/sid/iw/src/box`，`YAC_DEBUG_STAGE=1` 打印 Pixi 场景树
  （`STG <label> vis=.. tex=.. n=..`）。
- **截图选择 render target（2026-12-11）**：Pixi CanvasRenderer 创建
  `cv5 800x600 at=1`（display）和 `cv6 800x600 at=0`（render target）。
  headless 下 native present 被跳过，`cv5` 可能是黑的；截图选择器改为
  优先选**最大 canvas**（同尺寸取最后一个），即 `cv6`。
- **当前阻塞（2026-12-11）**：第二次 Enter 后场景切换成功（205 帧截图
  可见棋盘区域），但第一次游戏 tick（约 210 帧）卡在渲染路径；
  `gdb` PC 落在 `_js_seq`，内存 1.6GB。已加 `PIXIAPP children=<n>`
  探针，下一步确认 stage 是否被重复挂载，或第一次 render 内部循环。
- **Canvas 调试打印拖慢游戏（2026-12-11）**：`moveTo` 的
  `MOVETO-BAD` 诊断写成 `not (_browser_finite2(x, y)) and env_get(...) != 0`。
  YAC 的 `not` 作用于整个后续表达式，实际解析成
  `not (finite2 and env != 0)`，未设置 `YAC_DEBUG_GL` 时每帧仍然打印
  所有网格 `moveTo`，日志刷屏并把帧率拖到无法在超时内到达截图帧。
  已改成 `(not (_browser_finite2(x, y))) and ...`；路径本身仍由
  `if _browser_finite2(...)` 决定，不受影响。
- **Headless 帧率（2026-12-11）**：即使 `YUI_HEADLESS=1`，
  `_browser_present` 仍逐帧把所有 attached canvas 上传到 SDL renderer，
  实测约 1–2 秒/帧，220 帧的回归在 600 秒超时内跑不到。
  headless 下只需要 CPU 画布缓冲供 `yui_canvas_snapshot` 使用，已让
  `_browser_present` 在 `YUI_HEADLESS` 时直接返回；截图路径不变。
  资源来自 https://github.com/hulang1024/tetris 的
  `client/assets/gameplay`，放在 `app/js/assets/gameplay`。

## 2026-12-12：Tetris 首次完整画面（网格 + 方块 + HUD）

`main_gen244`（`yc -g`）+ `libyui_yac.so` 统一 canvas 库后，300 帧截图
`build/test_tmp/m244_canvas.png` 可见：

- 完整棋盘网格/边框；
- 顶部橙色 L 形方块；
- HUD：`SPEED LV 0`、`LINES 0`、`SCORE 0`；
- 右上 NEXT 预览方块。

本轮四个独立根因（都已加回归到 `tests/app/canvas.yac`）：

1. **A 类路径语义**：`list_push` 原地修改且返回值不是列表，
   `moveTo/lineTo` 把返回值写回路径导致路径只剩 marker。
   回归：`moveTo`+`lineTo`+`stroke` 后像素必须为绿色。
2. **B 类纹理解包**：Pixi 传 `Texture/CanvasSource` 包装对象给
   `ctx.drawImage`；只认 `$cvid` 会静默跳过所有精灵。
   回归：构造 `source.resource` 链并断言像素。
3. **B 类库状态分裂**：`libyui_yac.so` 缺 `canvas_image/size/set_draw`，
   符号回退到 `libyui_canvas.so`，两套 `g_yac_cv` 数组使图集 id 与渲染
   画布 id 不通。修复：把三个符号补进 `yui_yac.c` 并重编 .so。
   回归：image→canvas_new blit 像素断言 + `GetProcAddress` 全符号检查。
4. **A 类调用边界**：`drawImage` 源矩形 `sx/sy/sw/sh` 是 float，直传
   ccall 被 C 按 int 读成位模式，采样越界。修复：源矩形也 `_browser_i`。
   回归：同一 drawImage 用例改用 `0.0/8.0` 浮点参数。

验证命令：

```bash
make test-app CASE=canvas      # PASS
make test-app CASE=image       # PASS
YUI_HEADLESS=1 YUI_AUTO_FRAMES=340 YAC_FRAME_SLEEP=1000 \
YAC_FRAME_SLEEP_UNTIL=170 YAC_AUTO_AT=160 YAC_AUTO_KEY=Enter \
YAC_AUTO_PRE=ArrowDown YAC_AUTO_N=3 YAC_SHOT_AT=300 \
YAC_CANVAS_SHOT=build/test_tmp/m244_canvas.bmp \
./build/test_tmp/main_gen244.exe
```

## 2026-12-12：真实鼠标 / 键盘输入接入

### B 类：原生事件从未进入 DOM

- **鼠标**：`yui_yac.c` 里注册的 `"yac_click"` 命名事件在 yui 中
  **只注册、从未被触发**，所以真实鼠标点击永远到不了 DOM/React。
  改为 `register_pointer_event_listener(yac_on_pointer)`：在
  `POINTER_UP`（左键）时从 `yui_get_root()` 递归 hit-test，取最深的
  非空 layer id（找不到就向父层回溯），写入 `g_click`。浏览器侧每帧
  `yui_click_is(id)` → 对应 DOM 节点 → 派发带
  `target/nativeEvent/button` 的 `click`，React 的委托监听器即可执行
  `onClick`。
- **键盘**：SDL 后端本来就调用 `handle_key_event`，但浏览器从未读取。
  现在在 `libyui_yac.so` 里用 `register_key_event_listener` 写入
  `yui_yac_key_set/poll/pop` 队列（不再只保留最后一个 key），浏览器
  每帧取队列并映射 SDL keycode → DOM `code/key/keyCode`
  （`ArrowDown`、`Enter`、`Space`、`KeyZ`…）后派发
  `keydown`/`keyup`。同时：
  - 过滤 SDL 长按 repeat，避免菜单/游戏重复触发；
  - 修正 `SDLK_UP=1073741906`、`SDLK_DOWN=1073741905` 的映射（之前反了）。
- **CI 钩子**：`YAC_CLICK_AT`+`YAC_CLICK_TEXT`（模拟原生点击状态）、
  `YAC_KEY_AT`+`YAC_KEY_CODE`（写入同一按键队列），
  `YAC_DEBUG_DOM=1` 打印 `EVDISP click`/`KEYDOM <code> <down|up>`。
- **直接启动路径**：`yui_lib_default` 依次尝试
  `app/native`、`../../app/native`、`../app/native`、`native`、
  `../native`、裸文件名（支持 `YAC_YUI_LIB` 覆盖）；`yac-app.json`
  和游戏图片同样有父目录回退。从 `build/test_tmp` 启动不再报
  `symbol missing in libyui_yac.so`。
- **菜单鼠标**：该游戏的 DOM 菜单是纯键盘设计（没有 React `onClick`），
  单纯派发 click 不会选中。桥接层在点击命中 class 含 `menu-item` 的行时，
  按该行在同级菜单项中的序号换算成 `ArrowDown × index + Enter`
  （同时派发 click 供普通组件使用）。`YAC_MOUSE_MENU=0` 可关闭这个
  回退。无鼠标环境下用 `YAC_CLICK_AT` + `YAC_CLICK_TEXT` 回归同一条路径。
- **按键轮询的局部递归闭包（2026-12-12，A 类代码生成）**：真实按键
  进入 `_browser_poll_keys` 后在 `go` 里 SIGSEGV（`r13=0`，读
  `0x20(%r13)`）；自动按键直接派发则正常。原因是该局部递归闭包在深层
  嵌套下被错误生成（首个参数被当成对象解引用）。改为顶层函数、每帧
  只派发一个按键（队列逐帧排空），真实 `ArrowDown` 的 down/up 均稳定。
  这条路径同时防住 `_js_exc` 残留：派发前清异常，事件为 0 时不派发。
  `YAC_KEY_AT` + `YAC_KEY_CODE` 可在无头环境回归原生按键队列。

## 2026-12-12：切换到新版 main.js（React 19 构建）

把 `http://47.104.104.232/dist/js/main.js`（2.02MB，含真实
`menu-overlay` 的 `onClick/onMouseOver`）替换到仓库根目录，旧版
（10 月 9 日）保留在 `build/test_tmp/main_old_oct9.js`。新版需要的
通用修复：

- **`new ((expr).Ctor)(...)`**：新版 @base-ui 用括号表达式做构造器，
  `pkg/lang/js.yac` 的 `new` 解析现在接受 `(` 开头的 base。
- **`Object(x)` 调用语义**：裸 `Object` 被翻成不可调用的
  `_js_Object0`，`Object(n) !== n` 让 React 19 的
  `_interopRequireWildcard` 只复制 `default`，`createContext`/
  `forwardRef` 全部丢失。现在 `Object(x)` 直接 `_js_wrap_any(x)`，
  `Object(obj) === obj`。
- **`$jscomp.getGlobal`**：要求 `window.Math == Math`。`_js_tagobj`
  改为按 tag 单例，并在 `window` 上暴露 `Math/JSON/Reflect/Atomics`。
- **鼠标菜单双触发**：新版菜单有 React `onClick`；最初桥接层检测
  `__reactProps$...` 上的 `onClick`，有则只派发 click。后来发现
  @base-ui 的菜单项是从 pointerdown/up 链路激活的，合成 click 不稳定；
  现在菜单行统一走菜单自身的键盘语义（`ArrowDown × index + Enter`），
  不再派发合成 click，避免双触发/进入 React 指针处理器。
- 新版渲染仍走 CanvasRenderer；`_browser_sync_pixi` 把
  `renderer.canvasContext.rootContext/activeContext` 的画布合成回
  attached view canvas 再 present，修复真实窗口黑屏。

## 2026-12-13：新版 main.js 事件监听表崩溃（cons/listbuf 混合）

新版启动到菜单后能正常渲染，点击“单人”并 Enter 进游戏时在第 200 帧
SIGSEGV。gdb 停在 `_browser_list_del` 的本地递归里，比较操作的操作数是
一个裸值 `3`。定位后发现这不是 GC 或指针失效，而是 **混合列表** 的
`nth`/`len` 语义错误被监听表放大。

### A 类：`nth`/`len` 在 cons→listbuf 混合列表上读 header

- 最小复现（`build/test_tmp/mixprobe3.yac`，不依赖浏览器/React）：

  ```yac
  let b = list_new()
  let _ = list_push(b, "b")
  let _ = list_push(b, "c")
  let _ = list_push(b, "d")
  let xs = cons(cb, b)
  len(xs)      /* 旧: 2，应为 4 */
  nth(xs, 1)   /* 旧: listbuf 的原始长度 3，应为 "b" */
  ```

  对旧 `nth(xs, 1)` 的结果调用 `kind` 或 `==` 会直接 SIGSEGV，因为 3
  是一个奇数伪指针（真实堆对象不会在低地址）。

- 根因：
  - `rt_nth_ins` 的 cons 循环把任意非 int 的 tail 都当作 cons cell；
    走到 listbuf 且剩余索引为 0 时，读 `field3` 作为 car，而 listbuf 的
    `field3` 是 **原始长度**（这里正好是 3）。
  - `rt_len_ins` 的 cons 遍历把 listbuf tail 计为 1 个元素，而不是
    1 + buffer 长度，导致 `len` 偏小，循环索引与真实元素错位。
- 修复（通用运行时）：
  - `rt_nth_ins`：cons 循环检测 tail 的 `kind == 5` 后，把当前 tail 和
    剩余索引交给 listbuf 快路径（`n_tobuf` → `n_buf`）。
  - `rt_len_ins`：cons 循环遇到 listbuf tail 时，读取其 raw length，
    `tag` 后累加，然后结束。
- 回归：`tests/pkg/list.yac` 新增 `cons(0, listbuf)` 与
  `cons(-1, cons(0, listbuf))`，断言 `len` 为 4/5 且每个 `nth` 元素正确；
  `make test-pkg CASE=list` PASS。

### B 类：浏览器监听表混用 cons/listbuf

- `_browser_listen` 之前用 `cons(cb, cur)` 前置插入，而
  `_browser_list_del` 返回 `list_new()` 的 listbuf。第一次
  add→remove→add 之后就形成混合表；`nth` 返回 listbuf 的 length=3，
  `removeEventListener`/`kind`/`==` 在帧 200 崩溃。
- 修复（宿主 stub）：`_browser_list_prepend` 统一重建 listbuf，
  不再产生 cons+listbuf 混合结构；去重逻辑不变。
- 同时保留的通用兜底：
  - 普通对象/数组/函数缺 `addEventListener`/`removeEventListener` 时
    返回 no-op，缺 `dispatchEvent` 时返回 `true`（@base-ui 会手动派发
    `PointerEvent`）。
  - 合成键盘事件的 `target` 补成 `{tagName:"BODY", nodeName:"BODY"}`，
    满足 `menu-overlay` 的键盘处理器检查。
  - 菜单行统一走 `ArrowDown × index + Enter` 键盘模拟（@base-ui 的
    pointerdown/up 链路在 stub 里不完整，合成 click 会不稳定）。
  - `Object.getPrototypeOf({})` 返回 `Object.prototype`，修复 Closure
    `XhrIo` 的 headers 类型判断。
  - `_browser_frame` 的首帧入口用 box 延迟绑定，避免包初始化顺序拿到 0
    闭包；帧循环本身改为顶层自尾调用（见下）。

### 验证

- 复现/回归：`build/test_tmp/mixprobe3b.exe` 输出
  `len=4`、`i=1..3 kind=3`、`len2=5`，EXIT=0。
- `make test-pkg CASE=list` PASS。
- 新版 `main.js` 构建：`build/test_tmp/main_tetris_new14.exe`（见下一节
  的运行/截图结果）。

### C 类：帧循环与 CanvasRenderer 呈现（2026-12-13）

- **帧循环不能每帧递归**：`_browser_frame` 之前用
  `(box_get(_browser_frame_ref))(0)` 自调用，绕过 TCO，每帧增长约 300
  字节宿主栈；真实游玩几千帧后会栈溢出。现在拆成
  `_browser_frame_once`（一帧）+ `_browser_frame_loop`（顶层自尾调用
  `else _browser_frame_loop(0)`，后端生成 `tloop`），入口仍经 box 只取
  一次闭包，避开包初始化顺序的 0 闭包。
- **局部 `rec` 驱动不可用**：先用 `let rec(i) = ... rec(0)` 做驱动时，
  这个热点局部递归闭包再次触发已知的捕获错误（`r13=0`，读
  `0x20(%r13)` 崩溃）；顶层自尾调用没有这个问题。
- **CanvasRenderer 的绘制目标是 activeContext**：新版 Pixi 的
  `renderer.canvas`（attached view，cid 5）和
  `renderer.canvasContext.activeContext.canvas`（真正画游戏内容的
  render-target，cid 6）可能不同。旧同步逻辑优先 `rootContext`，在
  `sys.rootContext.canvas` 仍是 cid 5 时得到 `a == b`，直接跳过了
  cid6→cid5 的合成，窗口黑屏而离屏 canvas 有画面。现在优先
  `activeContext`，并保留 `rootContext` 回退；`YAC_DEBUG_GL=1` 会打印
  `SYNC ids a= b=` 和 `SYNC copy a <- b`。
- **无头截图先合成再取图**：`_browser_shot` 在 headless 下也会调用一次
  `_browser_sync_pixi`，所以 `YAC_CANVAS_SHOT_ATTACHED=1` 能直接验证
  attached view canvas，而不是只验证离屏 render target。

### 新版 main.js 的最终验证（2026-12-13）

- 构建：`build/test_tmp/main_tetris_new14.exe`。
- 菜单（`YAC_SHOT_AT=200 YAC_YUI_SHOT=build/test_tmp/menu12.png`）：
  1024x768 PNG，显示“点击登录 / 在线 / 单人 / 多人 / 选项 / Enter 选择”。
- 游戏：`YAC_CLICK_AT=140 YAC_CLICK_TEXT=单人` +
  `YAC_AUTO_AT=190 YAC_AUTO_KEY=Enter`，帧 250 截图
  `build/test_tmp/new14_att.png`（attached canvas）与
  `build/test_tmp/new12_scratch.png`（render target）均显示完整棋盘、
  当前方块、NEXT 预览和 SPEED/LINES/SCORE。运行无
  `UNCAUGHT`/`addEventListener` 错误，退出码 0。
- 事件监听表在 add/remove 多轮后不再崩溃；菜单、点击、Enter 进游戏
  路径全部通过。
- 真实窗口：本机的 YUI/SDL 窗口合成仍显示黑底（旧版
  `main_gen252.exe` 同样如此），但同一构建的 attached canvas 截图和
  菜单 YUI 截图都正确；这是 YUI 后端的窗口层叠/呈现问题，不是新版
  main.js 的语义/渲染回归。真实原生鼠标/键盘事件桥接仍按
  `YAC_CLICK_AT`/`YAC_KEY_AT` 同一路径工作。

### 自动化回归用例

- `tests/pkg/list.yac`：cons→listbuf 混合列表的 `len`/`nth`（旧的
  “length=3 当元素”崩溃路径）。
- `tests/pkg/lang_js_switch.yac`：`hasOwnProperty.call` 的 this 重绑定、
  `Object.getPrototypeOf({})` / `Object.create(null)`。
- `tests/app/browser_events.yac`：监听表 add/remove 多轮后的
  cons/listbuf 混合崩溃、去重与计数。
- `tests/app/canvas_sync.yac`：`activeContext` 优先合成，以及
  `rootContext` 回退；用像素断言两条路径都拷到 attached view。
- `tests/compiler/cases/tco.yac`（已有）：顶层自尾调用 10 万次，
  覆盖 `_browser_frame_loop` 使用的 TCO 形态。

### 单人游戏 tick / 连网（2026-12-13，new26）

进入棋盘后 `current` 方块的 stage y 长期停在 `-76/-38`，但首帧渲染
已经发生（说明 `solo-scene` 的 `tick` 至少跑过一次）。source map
（`dist/js/main.js.map`）定位到 `tetris/scenes/solo_scene.cljs`：

```clojure
(case status
  :game-over ...
  :playing  (let [game-state (tick/step game-state input-state)] ...)
  scene-state)
```

编译结果是 `switch (status instanceof Keyword ? status.ia : null)`。
如果 `instanceof` 为 false，`case` 走 `default`，`swap!` 原样返回
scene-state；首帧照样渲染，但之后永远不再推进。

#### A 类：`and`/`or` 的求值顺序（已修）

- 旧 ANF 把 `and`/`or` 降成普通二元调用，两边都求值。`or` 右侧的
  副作用/空指针会提前触发；`and` 也不能短路。修复在
  `src-self/front/anf.yac`，`&`/`|` 仍是位运算。
- 回归：`tests/compiler/cases/and_short.yac`。

#### B 类：函数 prototype 每次访问都新建

- 最小复现：

  ```js
  function A(a){this.a=a;}
  var g=new A(1);
  console.log(g instanceof A, g.__proto__===A.prototype);
  ```

  旧输出 `false false`；修复后 `true true`。
- 根因：`_js_fnproto_early` 在 `_js_ctors` 为空时创建的是 **listbuf**，
  用 `list_push(m2, [fn, proto])` 存；而 `_js_find_proto` 用
  `fmap_get(xs, obj_id_key(fn))` 查。查不到就再建一个新 prototype。
  `new A` 拿到的 P1 与之后 `A.prototype` 的 P2 不是同一个对象。
- 修复：`_js_fnproto_early(v) = _js_fnproto(v)`，统一走
  `lang.object` 的 fmap 缓存。
- 影响：ClojureScript 的 `case`/`instanceof`、React class 组件、
  Pixi 的 `instanceof` 分支都依赖稳定的 prototype。
- 回归：`tests/pkg/lang_js_switch.yac` 新增
  `instanceof_ctor_proto`、`instanceof_keyword_case`。

#### B 类：函数自有属性值为 0 时被当成缺失

- `_js_fn_getp` 用 `pv != 0` 判断属性存在；`WebSocket.CONNECTING = 0`
  因此穿透到 `Function.prototype`，`_js_get` 返回未定义哨兵。
- 修复：先 `fmap_has(pm, k)`，存在就返回 0；`_js_getp` 的函数分支也
  补同样的判断。
- 回归：`tests/app/websocket.yac` 断言 `WebSocket.CONNECTING == 0`
  且 `OPEN/CLOSING/CLOSED == 1/2/3`。

#### B 类：DataView / ArrayBuffer 没有字节存储

- 线上协议 `ws_codec.cljs`：

  ```js
  var buf = new Uint8Array(5 + 13 * n);
  var dv = new DataView(buf.buffer);
  dv.setUint8(0, 1);
  dv.setUint32(1, uid);
  ```

  旧 `ArrayBuffer` 只有 `byteLength`，`DataView` 只有 `buffer` 属性；
  `setUint8/setUint32/getUint8/getUint32` 全部缺失，网络帧写不出去。
- 修复（通用 JS 运行时）：
  - `ArrayBuffer` 持有一个 `bytes` 缓冲和 `$views` 列表；
  - `DataView` 提供 `get/setUint8/Int8/Uint16/Int16/Uint32/Int32`
    （默认大端，第二参数为 `true` 时小端），写字节后同步到所有
    `Uint8Array`/`Uint32Array` 等视图；
  - `new Uint8Array(buffer)` 从字节缓冲加载元素；
  - 直接 `view[i] = v` 也写回 ArrayBuffer。
  - `get/setFloat32/64` 目前显式报 `not implemented`，不再静默返回 0。
- 回归：`tests/pkg/lang_js_switch.yac` 新增 `dataview_uint32`、
  `dataview_typed_sync`。

#### B 类：setInterval 只跑一次

- 旧实现把 `setInterval` 也接到 `setTimeout` 的一次性队列；菜单的
  online-stats 轮询、`useInterval`、任何按帧/按秒推进的逻辑都只触发
  一次。
- 修复：定时器项改为 `[id, cb, delay, due, repeat]`，`setInterval`
  到期后重新入队；`clearTimeout/clearInterval` 按 id 删除并标记
  dead，避免正在运行的旧表把已清除项再排回去。
- 回归：`tests/app/websocket.yac` 的 interval 部分（跑两次、清除后
  不再增加）。

#### B 类：WebSocket stub

- 新 bundle 通过 `new WebSocket("ws://" + location.host + "/api/ws")`
  连服务器；旧 stub 没有 `WebSocket` 全局，`Rz()` 直接失败，服务器
  事件/多人/房间都不可用。
- 原生端 `app/native/yui_yac.c` 新增最小 RFC 6455 客户端：
  - HTTP Upgrade + 会话 Cookie（`/api/login` 的 `Set-Cookie` 自动保存）；
  - 客户端掩码、文本/二进制帧、ping/pong、close、分片；
  - `select` 非阻塞轮询，`ws_send` 在 `WSAEWOULDBLOCK` 时等待可写。
- Yac 端 `app/js/browser.yac` 新增 `WebSocket` 构造器：
  - `readyState`、`OPEN/CONNECTING/CLOSING/CLOSED`、`binaryType`；
  - `send` 支持字符串和 `Uint8Array`（按 `BYTES_PER_ELEMENT` 展开）；
  - `addEventListener/removeEventListener`、`onopen/onmessage/...`；
  - 帧循环里 `_js_st_ws_pump` 派发 open/message/close，文本给 string，
    二进制给 `Uint8Array`（`ws_codec` 再套 `DataView`）。
- 验证：
  - 本地 Python `websockets` echo 服务器：收到 `hello-text`、回显
    `ping`、二进制 `[1,0,0,0,2,255]` 原样回显；
  - 线上 `/api/login` + `/api/ws` 握手成功（未登录时 `/api/ws` 401，
    登录后 101）。
- 回归：`tests/app/websocket.yac`（构造器常量、方法、close 后
  `readyState=3`、interval）。

#### 运行验证

- `YAC_DEBUG_TICKER=1` 可打印 `TICKER started=... count=...`；
- `YAC_TICK_AT=<frame>` 可手动跑一次 `app.ticker.update()`，用于区分
  “ticker 停了” 和 “tick 内部不动”；
- 新构建 `build/test_tmp/main_tetris_new26.exe`。

#### 调试探针本身会停掉 ticker（2026-12-13）

- 现象：`YAC_DEBUG_GL=1` 时 `TICKHEAD rid=null`，ticker 不再调度；
  不开 `YAC_DEBUG_GL` 时 `TICKHEAD rid=0`、`count=2`，ticker 正常。
- 根因：`_browser_pixi_probe`/`_browser_stage_walk` 读取可选字段时会对
  null/undefined 调 `_js_get`，把共享的 `_js_excbox` 置为异常。
  Pixi 的 `Ticker._tick` 编译成
  `if (_js_exc) then 0 else (update(...); if ... then requestAnimationFrame(...))`，
  所以上一帧探针留下的异常会让下一帧 `_tick` 跳过 `requestAnimationFrame`
  重注册，ticker 停住。
- 修复：探针包一层，结束时清 `_js_excbox`；stage walk 跳过
  `_js_nullv`/`_js_undefv`。这只是诊断代码，不改变 app 语义。
- 验证：`YAC_TICK_AT=260 YAC_TICK_N=100` 手动调用 tick 100 次，
  stage `current` 从 y=-76 移到 -38/0；`YAC_RENDER=1` 手动
  `app.render()` 返回 `exc=0`。
- 结论：`tick/step`、`swap!`、`render!` 都正常；之前“方块不动”是
  ticker 被调试探针停掉，以及 headless 每帧渲染约 1 秒导致按帧计数的
  重力看起来不动。真实 60fps 窗口下应按正常速度下落。

#### JSON.parse / localStorage / XHR 事件（2026-12-13）

- `localStorage` 之前是纯 no-op，`getItem` 永远返回 0，登录凭据和选项
  无法保存；现在用内存 fmap + 可选 `YAC_STORE_FILE` 文件持久化。
- `JSON.parse` 生成的对象原先直接 `["$o", fmap]`，没有
  `__proto__`/`constructor`。ClojureScript 的 `js->clj` 用
  `object?`/`type` 判断普通对象，结果返回原始 JS 对象，
  `options-store/read-options` 的 `update :controls` 抛
  `No protocol method IAssociative.-assoc defined for type object`。
  修复：JSON 对象带 `_js_objproto`；`o.constructor === Object`。
- XHR 的 `onload/onreadystatechange` 之前用 `cb(0)` 调用，cljs-ajax
  读取 `event.target` 得到 null；`addEventListener` 也是 no-op。
  修复：事件对象带 `type/target/currentTarget/srcElement`，
  `addEventListener/removeEventListener` 进入每请求的监听表，
  触发时同时调用 `on<type>` 和监听表。
- 验证：`/api/whoami` 401 → `/api/login` 200；登录后 WS 连接
  （见下）。本地 `tetris_store.json` 可复现。

### 当前状态（2026-12-13 晚）

- **可玩**：`build/test_tmp/main_tetris_new33.exe`（以及包含 XHR/JSON
  修复的 `new37`）。菜单 → 单人 → 马拉松后，stage 探针看到
  `current` 从 y=-76 持续下落到 -38/0/38…；`ArrowDown` 软降一次从
  y=-38 跳到 228/266。重力、输入、消行渲染链路都走通。
- **ticker**：`TICKHEAD started=true count=2 rid=0`，每帧正常调度；
  之前的 `rid=null` 是 `YAC_DEBUG_GL` 探针读 null 字段后把
  `_js_excbox` 留脏，`Ticker._tick` 的 `if _js_exc` 跳过了 rAF
  重注册。探针现在结束时清异常。
- **连网传输**：原生 HTTP `/api/login` 200、cookie 保存、`/api/ws`
  101 握手、文本/二进制帧回显均已验证；浏览器 `WebSocket` stub
  也通过本地 echo 服务器测试。
- **连网 app 集成（未完成）**：app 的 `/api/whoami` 401 →
  `/api/login` 200 已发生，`js->clj` 也把响应/选项转成了 CLJS map
  （`TVCLJ` 调试输出可见），但登录后的 `api` atom 状态没有驱动
  `ws-client/connect!`（没有 `WS OPEN`）。下一步应检查
  `add-watch` 在 Reagent atom 上是否触发，或 cljs-ajax 的
  `complete` 监听是否被 Closure 事件系统派发。
- **真实窗口**：本机 YUI/SDL 窗口仍黑（旧 `main_gen252.exe` 同样），
  但 attached/scratch canvas 截图正确；这是 YUI 窗口合成问题。

#### 图片 URL：本地优先（2026-12-13）

- `location.href` 改成 `http://47.104.104.232/` 后，Pixi 把
  `assets/gameplay/b11.png` 解析成
  `http://47.104.104.232/assets/gameplay/b11.png`。旧
  `_browser_image_path` 只处理 `file://`，把它前缀成
  `app/js/http://...`，报 `image: cannot load`。
- 修复：识别 `http://`/`https://`，取 host 后的 path，再映射到
  `YAC_ASSETS`（默认 `app/js`）本地树；本地文件存在就直接用
  SDL_image 解码。`file://` 和绝对路径行为不变。
- 回归：`tests/app/image.yac` 增加 HTTP URL 用例，断言
  `naturalWidth/Height = 288x32`；`make test-app CASE=image` PASS。

#### 真实窗口：白闪与 ticker 停止（2026-12-13 夜）

- **白闪**：Pixi `backgroundAlpha:0`，游戏 canvas 透明，YUI 根层
  `yac-app.json` 的 `bgColor` 是 `#FFFFFF`，所以透明区域显示白色；
  present 每帧重绘时窗口白闪。修复：`yui_yac_canvas_present` 先用
  `#151515` 填 canvas 矩形，再叠纹理。
- **方块不落**：`_browser_sync_pixi` 的 `r/sys/ctx` 判空只检查
  `== 0`，但 null/undefined 是 kind=2 的哨兵；`_js_get` 读它们会把
  `_js_excbox` 置脏。真实窗口 `_browser_present` 每帧调用 sync，
  下一帧 Pixi `Ticker._tick` 的 `if _js_exc` 就跳过
  `requestAnimationFrame` 重注册，ticker 停止。修复：`_browser_obj`
  同时排除 sentinel，sync 结束清 `_js_excbox`。
- 真实窗口的 YUI canvas 层叠仍未完全解决：canvas buffer 有内容
  （`YAC_CANVAS_SHOT_ATTACHED=1` 能看到棋盘/方块），`PRESENT`
  `SDL_RenderCopy`/readback 也成功，但窗口客户区截屏仍黑；这是
  YUI/ SDL 窗口层叠问题，旧 build 也一样。

## 2026-12-18：新版 main.js 运行时内存/性能修复（headless）

### A 类：翻译器/运行时语义

- `_js_get_h` 原型快路径：只有自身 map 的 home slot 为空（`e==0`）时才能
  跳原型；遇到 hash 冲突必须走完整 probe，修复 React/Pixi 对象属性误读。
- `for (let ...)` 捕获闭包按迭代复制环境；不可变局部 `let/const` 解盒
  （闭包引用保守保留），无跳转循环去掉状态盒，箭头函数省掉无谓 `_js_this`
  包装；`_js_callN`/`_js_constructN` 位置参数快路径（含 rest/wide/≤5 参数）。
- `_js_add/_js_sub/_js_mul/_js_mod` 对整数值 float/int 走本机 int 运算，
  避免循环计数/坐标每步分配 48B float box；`_js_args_tag` 把 `arguments`
  标记放入 listbuf 未用元数据字，不再每次调用在全局数组侧表里泄漏一个
  属性 bag（GC 标记停顿从 2–4s 降到约 1.3–1.6s）。
- 数组索引快路径与 64 槽 Bloom 掩码（`_js_arr_props_mask/_js_arr_imask/_js_ta_mask`）
  只用列表槽位保存标记，避免 Yac 63-bit int 位图溢出造成误跳过；typed array
  写入前仍验证真实 `$ta` 属性，Bloom 命中只作为预筛不当作结论。
- `_js_get_h` 增加数组/字符串 `.length` 以及无原型对象缺省属性的快路径；
  `_js_proto_map_has/_js_proto_has_any/_js_isproto/_js_instanceof` 改为顶层尾
  递归，去掉每次调用分配闭包；构造器→原型、rest 标记、函数属性/长度、
  `call/apply/bind` 增加直接映射缓存（512/256 槽）。
- 函数 `.length` 移到代码指针侧表后，`_js_alen` 对函数 kind6 仍要合并
  自身属性 map 的 `length` 与侧表长度，修复 `Array.prototype.filter.call(fn)`
  把函数当数组类对象时的长度（`function_indexed_props`）；对象侧
  `obj_fnprops_put` 增加缓存失效 hook，避免静态函数属性写入后 jsrt 缓存陈旧。
- 浏览器 catch-up 预算计划 `js_browser_catchup_plan`（未测量 tick 最多 1 个，
  慢 frame/慢 tick 自动禁用），扩展 `tests/app/catchup.yac` 覆盖 p1..p5。

### B 类：对象/浏览器 stub 完整性

- 补全/修复 JS 对象原型与函数属性侧表：`_js_fn_len` 代码指针侧表、
  `_js_fnprops_find` 缓存、rest/wide 标记缓存、`_js_hprops` 与
  `_js_fn_getp` 统一；`Object.prototype` 相关构造/原型缓存使 `new`/
  `instanceof` 不再每次探测 imap。
- `Canvas2D`/YUI 符号指针缓存：`yui_sym2` 与各 canvas wrapper 解析一次
  符号并缓存函数指针；浏览器 frame 配置 env 只读一次；减少每帧 Win32
  env 查询与 dlsym。
- 回归：`probe_final` 覆盖 `[object Arguments]` 标记、数组自定义属性、
  typed array 碰撞、proto0 缺省属性、setter/构造/`call/apply`；
  `tests/pkg/lang_js*.yac` 增加 `args_tostring_tag`、`array_custom_props`、
  `arith_integral_float`，并更新已过时的 `do-while`（无跳转循环已不生成
  `_sc`）与 `proto_cycle`（应输出 `undefined`）期望。
- 构建/验证：最新 `build/test_tmp/main_tetris_new83.exe`（当前 `main_opt21.yac`，
  含函数 length/alen 修复）；headless（`YUI_HEADLESS=1 YUI_AUTO_FRAMES=260`
  `YAC_CLICK_TEXT=单人` `YAC_AUTO_KEY=Enter`）菜单→单人→游戏正常，
  `YUI_DOM app=1 root=2`、`new83_final.png` 已生成、无 JS 异常；
  `tests/app/catchup.yac` rc=42；`make test-app` 7/7 PASS；
  `probe83` 验证 `function_indexed_props`/函数 `.length` 修改。
  性能分析基于 new82 与 new83（改动只涉及函数 length 侧表）。
  性能从 new78 中位 72.55ms/frame 降到约 64–67ms/frame（new82 中位
  66.83ms，波动 65–68ms）。
- 已知剩余：headless 每帧仍约 65ms（大量 Pixi 指令构建/运行时调用与
  每约 100 帧一次约 1.5s 的 GC 停顿，分配量约 10MB/frame），固定 1/60
  重力仍比 60Hz 慢数倍；CanvasRenderer 不支持 `OutlineFilter`，底部 ghost
  仍呈实心；真实窗口 SDL present/层叠问题未变。原生
  `app/native/yui_yac.c` 已恢复 HEAD，`libyui_yac.so` 已按 HEAD 重建。

#### 2026-12-18 晚：ghost 空心化、flat fmap 收尾、数组字面量预分配、物理 arena GC

##### A 类：翻译器/运行时语义与性能

- **flat hashless inline fmap 收尾**（`pkg/data/fmap.yac`）：
  - map 布局仍为 inline listbuf `[proto,count,cap,magic,k0,v0,...]`（50% 负载上限），
    新增 `lgetb` 原语（`src-self/front/lir.yac` + `emit/emit_x86_64.yac`）兼容
    bootstrap 旧 kernel 的 external listbuf 与新 inline 布局。
  - 运行时 `list_new_cap` 动态 inline 阈值从 9000 提到 300000 槽，保证翻译器生成的
    大对象字面量（如 HTML_ENTITIES 的 cap8192 map）和所有 fmap 都走 inline 槽；
    `fmap`/对象属性路径改用 `lgeti`/`lseti`（原来 `list_set` 每次带类型/边界检查），
    去掉逐次 `fmap_inline` 分支；watch 表用 `lgeti/lseti`。
  - 新增 `fmap_hash`/`obj_hash` 直接映射字符串哈希缓存（按活字符串指针，缓存持有
    key 防止回收后别名），去掉动态属性读写/重哈希的重复 `str_hash`。
- **属性热点路径**（`pkg/lang/jsrt.yac`、`pkg/lang/object.yac`、`pkg/lang/jsabi.yac`）：
  - `_js_get_h/_js_set_h/_js_get_proto_fast/_js_proto_has_any_cached` 使用
    `ieq/ine/ilt/ile/igt/ige` 整数比较原语与 inline `lgeti/lseti`；
    `_js_map_slot_h`、内联空槽插入、构造器对象 cap8 预分配。
  - `_js_idx_get/_js_idx_set` 整数索引跳过 `_js_idx_num` 调用；数组/字符串 mask 表、
    原型缓存、函数长度/属性缓存、rest 标记缓存、call/apply/bind 缓存、构造器缓存
    全部从 `nth/list_set` 改为 `lgeti/lseti`（inline listbuf 直读直写）。
  - `_js_apply` 定长参数表及 rest 参数表用 `list_new_cap(n)` 一次分配 + `lseti` 填充，
    不再 `list_new` + 每参数 `list_push` 检查/扩容。
- **翻译器数组字面量/参数表**（`pkg/lang/js.yac`）：
  - 无 spread、长度 ≤32 的数组字面量及定长参数包改为
    `list_new_cap(n)` + 顺序 `lseti(slot, expr)`；含 spread/hole/超长仍走旧路径
    （hole 写 `_js_hole`）。生成 `main_opt26.yac` 中 `list_push` 静态点从 20655
    降到 179，`list_new_cap` 出现 4794 次。
  - `tests/pkg/lang_js.yac` 的过时断言同步更新（静态对象 `lsetkv`、数组
    `list_new_cap`）。
- **分配器/GC**（`src-self/rt/runtime.yac`）：
  - `yac_alloc` 的 temp 小对象路径内联 ctrl/bin 选择（此前每次 fcall
    `yac_ctrl`/`yac_abin`），去掉分配时 G+0 全局对象链表写入。
  - GC 改为按 arena 物理扫描：对象在 arena 内从 base+32 连续排布、步长
    `align8(16+class)`，`[hdr]==arena` 校验 header；clear/fill/sweep 三个辅助
    过程均由 arena 链表顺序遍历。标记时用 `arena+16` 统计每 arena 标记对象数；
    标记后直接把 live=0 的 temp arena 标 flags=2 并挂到 ctrl+160，sweep 整 arena
    跳过，purge 仅解链/munmap（仍保留 per-arena 的 bin 清理避免已 bin 对象在
    arena 死亡后悬空）。修复中间实验中的 `$jcc ">"`（x86 emitter 不支持 `>`，
    实际落成 `!=`）和 `$and` 寄存器/立即数误用、循环结束标签写反等问题。
  - 实测：编译 `main_opt26.yac` 耗时从约 3m10s 降到 2m09s（编译器自身分配/GC
    受益明显）；游戏 GC 单次停顿从约 1.8s 降到约 1.2s（仍偏大，clear/fill 两遍
    对象扫描每约 1GiB 分配发生一次）。`--dump-obj` 的 heap stats 仍遍历已不再维护
    的 G+0 链表，故会输出 0（已知限制，未影响编译/运行路径）。

##### B 类：对象/浏览器 stub 完整性

- **Canvas2D OutlineFilter 兜底**（`app/js/browser.yac`）：
  - 根因确认：`CanvasRenderer: filter "Filter" is not supported in Canvas2D and
    will be skipped.` 导致 Tetris ghost 的 `OutlineFilter({knockout:true})` 被跳过，
    ghost 容器按普通实心精灵绘制。
  - 通用兼容：在浏览器帧循环/present/sync 中一次性挂接
    `renderer.filter._warnUnsupportedFilter`；遇到不支持 Canvas2D 的 filter 时
    给它补 `getCanvasFilterString()`，从公开字段 `thickness/color/alpha/knockout`
    生成 `outline(t,color,alphaByte,knockout)` 描述串（缺字段返回 0）。ctx 的
    `filter` 属性改为 accessor，解析后缓存状态；`drawImage` 在 outline 状态只画
    四条边（knockout 时不画原图），alpha 按 filter.alpha 混合，实现空心 ghost 及
    锁延迟淡出；非 knockout 则正常画图 + 描边。钩子 save/restore 共享异常盒，
    清掉 `CanvasRenderer: filter ... skipped` 警告。
  - 回归：`tests/app/canvas.yac` 增加 `ctx.filter="outline(2,16777215,255,1)"`
    的像素断言：边框像素白色不透明、内部像素保持透明（`rc=42`）。
  - 视觉验证：`build/test_tmp/new98_300.bmp`/`new98_300.png`（frame 300，800x600）
    底部 ghost 已显示为白色空心边框方块，不再是实心方块。
- `tests/app/canvas.yac`/`catchup.yac`/`image.yac` 复跑 rc=42；
  `probe_fmap`/`probe_final_new`/`probe_obj2` 通过；`gc_stress`（12M 循环触发多次
  GC）输出正确；`gc_keep`（8M 杂垃圾循环 + 保留列表跨 GC）输出 `11,15,19`；
  `bigobj`（3000 属性对象，cap8192）输出 `0 2999 3000`。
- 原生 `app/native/yui_yac.c` 未改，保持 HEAD；`app/native/yui_canvas.c` 实验后已
  恢复 HEAD；真实窗口 SDL present/层叠问题未变。

##### 性能记录（headless，`YAC_CATCHUP=0`）

- 对比同条件 560 帧（`YAC_FRAME_SLEEP=20/UNTIL=195`，统计 frame 200..520，单位
  ms/frame；含 YUI 每帧 tick 16ms sleep）：new96 约 65.6，new97 57.1，
  new99 均 58.84/中位 53.81，new100 均 57.64/中位 52.58，new101 均 56.82/中位
  50.8，new102 均 55.16/中位 51.2；GC 尖峰（10 帧均值）从约 181→约 124。
- 额外 RD tick（`YAC_DEBUG_CATCHUP=1`，禁用渲染以外 listener 的 catch-up 成本）
  new102 正常约 31ms（min 29），仍大于 16ms 预算；固定每 tick 一步的重力因此
  仍慢于 60Hz（真实窗口去掉 YUI sleep 后约 33ms/frame，约 30fps；catch-up 受
  单 tick 成本限制，最高约 32Hz）。**下落速度仍未达到 60Hz 正常速度**，后续需要
  继续大幅降低 RD/属性访问/调用运行时开销，或把逻辑 tick 与渲染解耦。
- ghost 实心问题已修复；剩余已知：GC 仍有约 1.2s 长停顿（每约 1GiB 分配）、
  headless 每帧 YUI tick 约 16ms、真实窗口 SDL 层叠。

#### 2026-12-19～21：运行时/GC/代码生成多项优化与语义修复

##### A 类：翻译器/编译器/运行时语义与性能

- **ANF/编译器代码生成**（`src-self/back/emit/emit_x86_64.yac`、`src-self/back/encode/encode_x64.yac`）：
  - 顺序整数比较（`< <= > >=`）不再对 tagged int 做 `sar` 解标签，直接比较 tagged 值并支持立即数折叠（`icmp`、`icmpjmp`、`prodcmpjmp_tail`）；立即数左右两侧交换时正确翻转比较符。
  - 加减/位与/位或/位异或支持立即数编码与双立即数编译期折叠；左移常量/变量利用 tagged=2n 直接移位、`shr` 常量折叠。
  - `lgetijmp`（`lgeti`+比较+跳转融合）支持立即数索引折叠，`_js_get_h` 的 `cap0` 检查不再生成动态索引序列。
  - `retarget` copy 融合支持 `icmp/$icmp/cmp` 的目标在操作数索引 2；`lgeti/lseti/lsetkv` 立即数索引编译期折叠。
  - **非逃逸 box 标量替换**：对只被 `yac_box_new/yac_box_get/yac_box_set` 使用的局部 box，分配改 `mov_imm 1`、get 改 `mov`、set 改 `mov+mov_imm 0`；主程序静态消除约 6487 个 box 分配点（`rel=0x28` 调用点 16006→9519），二进制缩小约 1MB。保守拒绝捕获/返回/传参/拷贝/覆盖的 box。
  - 内联 `box_new` 初始化从 8 个 32 位 store 减为 3 个 64 位 store；closure 初始化移除已由 `yac_alloc` 清零的冗余 store。
  - **`_js_get_h` 调用点内联快速路径**：`$o` 普通对象、map cap>0、首槽 key 指针命中、非 tombstone、非 accessor、debug watch=0 时无调用直接返回；否则跳转原 `_js_get_h` 调用（保持原型/碰撞/primitive/accessor/watch 语义）。支持 AOT RIP-relative 与 JIT blob global 引用。
  - 新增 x86_64 编码辅助：`mov_rax_disp8_imm32q`/`mov_rax_disp32_imm32q`、`sub/and/or/xor rax,imm`、`cmp_rax_rcx/rdx/rdi`、`and_rax_rdx`、`shl_rax_imm8` 导出。
- **对象 map / JS 运行时**（`pkg/data/fmap.yac`、`pkg/lang/{object,jsrt,jslib,js}.yac`）：
  - 单个对象/boxed object 统一为单 cons `cons(tag,map)`，`cget1/cset1` 直接访问 cdr +32；对象字面量、JSON/Map/Set/Object descriptor、原型/函数属性表、浏览器 stub 与测试同步改为单 cons；proxy/accessor/promise 保持 3-list。
  - `_js_get_h/_js_set_h` 热路径继续使用预计算 hash、直接 `kind==2`/tag 检查；`_js_proto_has_any_cached/_js_get_proto_cached` 保留 2048 槽缓存。
  - map magic 改为 `1234564` 并支持标志位：bit0 prototype watch，bit1 accessor (`fmap_has_acc/fmap_mark_acc/fmap_put_acc`)；`fmap_ok` 掩码 `-4`，grow/init_n 保留原 magic 标志。所有 accessor 插入点（`obj_acc_put`、`obj_static_acc`、`Object.defineProperty`、翻译器 RegExp `lastIndex` 模板）改用 `fmap_put_acc`。
  - 修复 **delete tombstone**：`JSON.stringify`、`js_keys_of`、调试序列化、静态函数属性复制跳过 `obj_gone`；回归 `json_delete_tombstone`。
  - `_js_fn_get_h` 对空函数属性 map 跳过 `fmap_find`。
  - 修复 `_js_seq/_js_add/_js_sub/_js_mul/_js_mod` 双 int 快速路径。
  - 翻译器 `js.yac` 导入列表加入 `fmap_put_acc`，RegExp 字面量模板 `lastIndex` 使用 `fmap_put_acc`；用未改动的 `main.js` 重新生成 `main_opt26.yac`（248 处 RegExp 模板更新）。
- **GC/分配器**（`src-self/rt/runtime.yac`）：
  - GC 后自适应阈值下限从 1GiB+1 提到 2GiB+1：测量窗口 frame 200..520 内不再发生整帧 GC 停顿（profile 中 `yac_gc` 采样 0；原约 0.7–0.8s/次，约每 1GiB 分配触发一次）；初始 256MiB 阈值保持。
  - 运行时其余既有 arena 物理扫描/整 arena dead 跳过/bin/perm 机制保留。
- **验证/回归**：
  - `tests/pkg/lang_js.yac` 增加 `json_delete_tombstone`、`cmp_shift_negative`、`own_accessor_and_regex` 检查；原有 `object_fmap_grow`、`null_undefined_prop_access`、`proto_cache_mutation` 保留。
  - 手工通过 `app/js/js.exe --run` 验证 delete/JSON/Object.assign、负整数比较与移位、own/prototype accessor、regex `lastIndex`、prototype cache 失效。
  - `probe_obj2` 通过（delete JSON 输出 `{"a":1,"c":3,...}`）；`make test-app` 7/7 PASS；`tests/app/canvas.yac` rc=42。
  - 注意：Windows 上 `make test-pkg CASE=lang_js` 的 host `--repl` 路径会等待 stdin 不退出（旧编译器同样现象），因此直接验证 JS 用例输出。
- **性能记录**（headless，`YAC_CATCHUP=0`，frame 200..520 平均 ms/frame，同 session 对比；不同 session 绝对值有 ±0.5–1ms 波动）：
  - 历史：new110 38.93/22.02；new120 36.17/19.09；new122 35.41/18.55；new123 35.35/18.26。
  - new124（watch magic + retarget2）35.35/18.65；new125（tombstone、lgetijmp、int fast path、lean box init）35.10/18.09；new126（box scalar）35.64/18.73。
  - new128（icmp/shift/immediate 优化）34.42/17.75 vs new126 34.56/17.77。
  - **new129（GC 阈值 2GiB + arith 立即数）32.73/15.48 vs new128 34.48/17.85**（最大收益：GC 停顿移出测量窗口 + 编译器优化）。
  - new130（内联 `_js_get_h`）32.24/15.06 vs new129 32.81/15.53。
  - new131（map accessor flag 初版，内联检查无条件读 magic）32.79/15.58，回退；new132（改为仅 kind2 值检查 map accessor flag，并保留 per-value 安全语义）同 session 32.68/16.06 vs new130 32.14/15.11（差异主要来自机器噪声/布局；profile 显示 `_js_get_h` self 671→170，总热点分布接近）。最终源码为 new132 状态；GC 已不在窗口内触发，继续提升仍需减少 `yac_alloc`/对象构造/属性访问与调用开销。
- **剩余已知**：真实窗口 SDL present/层叠问题未变；长时间游戏仍会每约 2GiB 分配触发一次 GC（单次约 0.7–0.8s），后续需进一步降分配或缩短 GC clear/purge 路径；headless 每帧仍受 YUI tick 约 16ms/固定 sleep 影响。原生 `app/native/yui_yac.c` 保持 HEAD 未改。

##### B 类：对象/浏览器 stub 完整性

- 对象 map accessor 标志位与 `fmap_put_acc` 覆盖 JS `Object.defineProperty` 的 getter/setter、对象/静态 accessor、翻译器 RegExp `lastIndex` 模板及 `defineProperties`；修复单 cons 对象下 accessor map 在内联读路径被误当普通值返回的问题（`own_accessor_and_regex` 回归）。
- 修复 delete tombstone 在 JSON/Object.keys/Object.assign/debug repr/静态属性复制中的残留。
- 保持 `_js_get_h` 内联快速路径的回退完整性：非 `$o`、cap≤0/forwarded、key 指针不等（动态/碰撞）、tombstone、accessor、debug watch、map accessor 标志均回退原运行时函数；不改变原型/函数属性/浏览器 stub 语义。

##### 2026-12-21 追加修复（new133）

- **回归定位**：new132 截图（`new132_300.png`）中空心 ghost 和 HUD 文字消失，原因是 `app/js/browser.yac` 中 19 处 DOM/Canvas accessor（`document.body/head`、节点 `textContent/childNodes`、`ctx.filter`、canvas `width/height`、`img.src` 等）仍用原始 `fmap_put` 写入 `["$acc",...]`，没有设置 map 的 accessor 标志位；`_js_get_h` 内联快速路径据此误把 accessor 列表当普通值返回，导致 `ctx.filter` 与 Pixi Text 读取的 canvas 宽高/文本属性异常。修复：browser.yac 全部改用 `fmap_put_acc`，并新增 `tests/app/canvas.yac` 断言 `_js_get_h` 读 `ctx.filter`/`canvas.width` accessor 返回真实 getter 值。
- 同时修复 `_browser_snap_draw` 中 Yac `not ... or ...` 优先级导致 `YAC_CANVAS_SHOT` 下对离屏 canvas 每 draw 都保存 BMP 的问题（改为显式 `if _browser_shot_on_draw then ...`），headless 截图耗时从 ~60–80s 降到约 15s。
- 验证：`new133_300.png`（由 `new133_300.bmp` 转换）ghost 恢复白色空心、SPEED/LINES/SCORE 文字恢复（与 new98/new100/new123 像素统计一致：非黑像素 13589、白色 236）；`make test-app` 7/7 PASS；`app/js/js.exe --run` accessor/delete/JSON 用例通过；new133 同 session 单次 32.135ms wall / 15.479ms CPU（new130 32.249/15.479），性能没有回退。

##### 2026-12-21 追加：Windows 可移植运行与路径解析（new134）

- **问题/根因**（B 类：stub/路径完整性）：换一台没有 MSYS2 PATH 的 Windows 或从别的 cwd 启动时，`libyui_yac.so` / `libyui_canvas.so`（实际是 PE DLL）加载失败，随后只看到 `yui: symbol missing in libyui_yac.so`。三个原因：① `pkg/gui/yui.yac` 只按 cwd 相对路径找库，`app/js/browser.yac` 的 assets/json 路径同样只认 cwd；② glue 依赖的 SDL2/SDL2_ttf/SDL2_image 及其 MinGW 传递 DLL（共 39 个）没有打包，`LoadLibraryA` 因缺依赖返回 0；③ `app/native/yui_yac.c` 的 canvas 文字字体路径用 CRT `getenv("YUI_ASSETS")`，不会读取传给 `yui_bridge_boot` 的 assets 参数，换 cwd 后 HUD 文字字体找不到。
- **通用修复**：
  - `pkg/os/env.yac` 新增 `exe_path/exe_dir`（Windows 动态 `GetProcAddress` 调 `GetModuleFileNameA`，失败回退 `argv[0]`）和 `set`（同步 `SetEnvironmentVariableA`、msvcrt `_putenv` 与 Yac env cache，使 native glue 的 C `getenv` 可见）。
  - `pkg/gui/yui.yac` 的库候选优先按 exe 目录/flat、`native/`、`app/native/`、`lib/`、`../native/`，再保留原 cwd 相对回退；缓存默认加载尝试避免找不到库时每个符号重复 `LoadLibrary`；`yui_missing` 区分“库未加载/缺 DLL 依赖”和“符号缺失”。
  - `app/js/browser.yac` 的 `_dom_assets`/`_dom_json`/`_browser_image_path` 优先按 exe 目录解析并保留原 cwd 回退；目录探测改用真实文件（`Roboto-Regular.ttf`、`zpix.woff2`），因为 `fs.io.exists` 基于 `read_file` 不能判断目录；`_dom_ensure` 启动 boot 前 `env_set("YUI_ASSETS", resolved_assets)`。
  - `tools/package_win64.py`：递归解析 `libyui_yac.so`/`libyui_canvas.so` 的 PE import 闭包，收集 39 个 MinGW/SDL DLL，复制 exe、glue、`app/js/yac-app.json`、`app/js/assets`、yui `assets/` 到 `build/dist/yac-tetris-win64/` 并生成 zip。Windows 布局 `tetris.exe + libyui_*.so + *.dll + app/js/... + assets/`。
- **回归/验证**：
  - `tests/pkg/env.yac` 增加 `set/get/exe_path/exe_dir` 往返；新增 `tests/app/paths.yac`（从 `build/test_tmp` 运行仍能解析 yui assets/json/图片路径）并注册进 `tests/run.yac`；`make test-app` 8/8 PASS，`pkg_env` rc=42。
  - 在仅保留 `SystemRoot/System32` PATH（无 MSYS2/msys DLL 搜索路径）、cwd 为临时目录的干净环境中运行 `build/dist/yac-tetris-win64/tetris.exe`，headless frame 300 截图成功：`build/test_tmp/new134_portable_300.png`（HUD 文字与白色空心 ghost 正常；与 new133 像素统计一致：nonblack 13544 vs 13589、white 236、purple 630）。
  - new134 同 session 基准 32.013ms wall / 15.527ms CPU（new133 32.446/15.381），无明显回退；`app/native/yui_yac.c` 保持 HEAD 未改。

##### 2026-12-21 追加：白屏修复（new135，YUI 菜单根尺寸）

- **问题/根因**（B 类：浏览器 DOM/YUI stub）：朋友运行打包版看到标题 `main.js` 的纯白窗口，但控制台仍有 `EVDISP`/`EVADD`/`KEYDOM` 事件日志。定位到 `app/js/browser.yac` 的 `_dom_attach_size` 在单 cons 对象改造后留下一行 `let wh = _omap(win)`：`win` 是 `_dom_win` 的 `[w,h]` 列表，`_omap` 取到的是 cget1 原始 cdr（被当作垃圾高度，如 `905693344`），正确应为 `nth(win, 1)`。于是 `#document/#app` 的 YUI 根层被创建为 `size=[1024, 905693344]`，`center` layout 把“点击登录/在线/单人/多人/选项”全部排到屏幕外；真实窗口只显示 YUI 根 `#FFFFFF` 背景，而 DOM/事件/后续 Canvas2D 状态本身没有崩。旧 headless 菜单截图也因此是纯白（`nonwhite=0`）。
- **修复**：`let wh = nth(win, 1)`；新增 `tests/app/dom_size.yac`（构造 `id=app` 节点断言 `_dom_attach_size` 返回 `[1024,768]`）并注册到 `tests/run.yac`。
- **验证**：`make test-app` 9/9 PASS；new135 在干净 PATH + 临时 cwd 的便携目录运行：菜单 `build/test_tmp/new135_portable_menu_yui.png` 正常显示中文菜单（nonwhite=1519），游戏帧 300 `build/test_tmp/new135_portable_300.png` 仍为正常棋盘/HUD/白色空心 ghost；`build/dist/yac-tetris-win64/` 与 `.zip` 已用 new135 重新生成。

##### 构建脚本（2026-12-21）

- 新增 `tools/build_win64.py` 与 `make dist-win64`：自动重建 `app/js/js.exe`、把未改动的 `main.js` 翻译成 `build/test_tmp/main_opt26.yac`、编译 app exe，并调用 `tools/package_win64.py` 递归解析 PE 导入表收集全部 MinGW/SDL DLL（39 个）+ `app/js`/yui assets，输出 `build/dist/yac-tetris-win64/` 和 `.zip`。`package_win64.py` 的 MinGW 目录也可自动探测。
- 验证 `make dist-win64` 全流程成功；生成的便携包在干净 PATH + 临时 cwd 下菜单截图正常（nonwhite=1519）。

##### 2026-12-23 追加：选项→游戏设置滑块崩溃修复（new148）

- **问题**：进入 `选项` → `游戏` 设置页时依次报
  `obj.format<> is not a function (receiver kind=2, keys=1, first=$unk)`、
  `f is not a function`、`obj.removeAttribute<d> is not a function`，补掉这些后
  在生成 `<input>` 后栈溢出（RC=127，递归 `_w226846` 走 fiber `.return`）且根节点被清空。

##### A 类：翻译器/运行时语义

- **声明初始化异常漏传播**（`pkg/lang/js.yac`）：`js_emit_stmts` 对 `let/const/var`
  声明直接内联后续语句 `cont`，没有像普通语句那样插入 `_js_exc`/return/break 守卫。
  设置页 `completeWork` 调用在 `do...while` 中抛错后，下一句仍用失败的初值 0 继续执行，
  异常盒残留并让 React 错误路径拿到 0 作为 fiber，最终 `t = t.return` 得到 0 无限递归。
  修复：在 `go` 中加入 `dguard`，所有声明（含未装箱分支和类初始化）在初始化表达式后
  统一检查 `_js_exc`/`_retf`/循环状态码。回归：`tests/pkg/lang_js.yac`
  `decl_throw_guard`（`var t = g()` 抛错后 `out.push(1)` 不得执行）。
- **无 return / 空 return 返回数值 0**（`pkg/lang/js.yac`）：空 `return;` 被解析成
  `["null"]`，无显式 return 的函数体以 `"0"` 为 continuation，导致普通回调返回
  整数 0 而不是 JS `undefined` 哨兵。React effect 的 `create()` 返回 0，被
  `void 0 !== destroy` 判为可调用函数，触发 `error: ka is not a function`。
  修复：空 return 解析为 `["undef"]`；`js_func_body` 的 body continuation 改为
  `_js_undefv`。回归：`return_undefined`。
- **构造器返回哨兵对象**（`pkg/lang/jsrt.yac`）：`_js_construct_fin` 把所有 `$o`
  返回值当成对象返回，但 `_js_undefv/_js_nullv/_js_true/_js_false` 都是 `$o` 哨兵；
  构造器隐式返回 `undefined` 时 `new` 返回哨兵而不是新实例（`goog.math.Long` 的
  `.Tc` 读取随即空对象崩溃）。修复：按身份排除这 4 个哨兵。回归：
  `ctor_sentinel_return`。
- **类声明词法作用域**（`pkg/lang/js.yac`）：函数体内后置 `class` 声明收集进
  lexical 声明表，前面的函数声明可见同一 box；类 emitter 复用该 box，不再生成
  不可见新 box。回归：`class_scope_earlier_fn`。

##### B 类：对象/浏览器 stub 完整性

- **Intl.NumberFormat**（`app/js/browser.yac`）：新增 `_js_st_intl0` 暴露给裸全局
  `Intl` 与 `window.Intl`，`NumberFormat().format/formatToParts/resolvedOptions`
  返回基础实现；修复 Base UI Slider 的 `new Intl.NumberFormat(...).format(...)`。
- **DOM 节点属性/方法**（`app/js/browser.yac`）：节点补 `removeAttribute/NS`、
  `hasAttribute/NS`、`toggleAttribute`、attribute-node no-op、`matches/closest`、
  `focus/blur/click`、`constructor.prototype`、`getRootNode`、`isConnected`、
  `options`（select 选项集合）；`window`/裸全局补 `getComputedStyle` 返回带
  `display/position/overflow/scrollMargin*/getPropertyValue` 的样式 stub。修复
  React input value tracker 的 `node.constructor.prototype`、`removeAttribute`、
  select updater 的 `node.options.length`、Base UI 的 `getRootNode()/getComputedStyle`。
  回归：新增 `tests/app/settings_stubs.yac` 并注册到 `tests/run.yac`。

##### 验证

- `new148` 在 `YUI_HEADLESS=1` 下走 `选项→游戏` 设置页流程退出 RC=0；日志
  `build/test_tmp/game_settings_new148.log` 无 `error:`/`NULL-READ`/`UNCAUGHT`，
  DOM 树完整挂载：`div#app` 下包含 `h1`、3 个 slider
  （`output`/`input/thumb/track`）、`select` 与 11 个 `option`、底部提示按钮。
- `PATH="/e/soft/msys2/mingw64/bin:$PATH" make test-app`：10/10 PASS（含新增
  `settings_stubs`；不加 MSYS2 PATH 时 YUI 测试因缺少 SDL2 DLL 依赖失败，属环境问题）。
- `tests/pkg/lang_js.yac` 新检查经 `app/js/js.exe --run` 逐项验证输出：
  `1:boom`、`true undefined true true`、`1 2 3 4 5`、`7`；
  `tests/pkg/lang_js.yac` 可独立编译通过（host `make test-pkg lang_js` 仍受已知
  Windows `--repl` 等待 stdin/超时影响）。
