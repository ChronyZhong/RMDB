# 实现聚合函数功能的修改清单

## 概述

聚合函数是SQL中一种特殊的函数，用于对一组值执行计算并返回单个值。常见的聚合函数包括 COUNT、SUM、AVG、MAX、MIN 等。实现聚合函数功能需要修改解析器、执行器、查询优化器等多个组件。

## 需要修改的文件

### 1. 解析器相关文件

#### `/home/zry/rmdb/src/parser/ast.h`
- 添加聚合函数类型枚举 (COUNT, SUM, MAX, MIN, AVG)
- 扩展 SelectStmt 结构，支持聚合函数、GROUP BY 和 HAVING 子句
- 添加相应的 AST 节点表示聚合函数表达式

#### `/home/zry/rmdb/src/parser/yacc.y`
- 为聚合函数和 GROUP BY、HAVING 子句添加语法规则
- 构建相应的语义值和抽象语法树节点

#### `/home/zry/rmdb/src/parser/lex.l`
- 添加新的关键词识别：GROUP BY, HAVING, COUNT, SUM, MAX, MIN, AVG

### 2. 执行器相关文件

#### `/home/zry/rmdb/src/execution/executor_abstract.h`
- 扩展抽象执行器接口，为聚合操作添加必要的方法

#### `/home/zry/rmdb/src/execution/execution_defs.h`
- 添加聚合函数类型的定义
- 扩展条件表达式，支持聚合函数

#### `/home/zry/rmdb/src/execution/execution_manager.cpp`
- 修改 `select_from` 方法，处理聚合结果的输出

#### `/home/zry/rmdb/src/execution/executor_aggregate.h`
- 实现聚合执行器（已有部分实现，需要完善）
  - 支持分组聚合操作 (GROUP BY)
  - 支持过滤条件 (HAVING)
  - 实现各种聚合函数 (COUNT, SUM, MAX, MIN, AVG)

### 3. 查询优化器相关文件

#### `/home/zry/rmdb/src/optimizer/planner.cpp`
- 扩展 `generate_select_plan` 方法，支持生成包含聚合操作的执行计划
- 添加对聚合操作的优化策略，例如提前过滤、聚合下推等

#### `/home/zry/rmdb/src/optimizer/planner.h`
- 添加处理聚合操作的相关方法声明

#### `/home/zry/rmdb/src/optimizer/plan.h`
- 添加聚合计划节点类型
- 扩展 Plan 结构，表示聚合操作

### 4. 系统管理器相关文件

#### `/home/zry/rmdb/src/system/sm_manager.h`
- 可能需要修改元数据结构，支持与聚合函数相关的信息

### 5. 门户接口相关文件

#### `/home/zry/rmdb/src/portal.h`
- 修改 `convert_plan_executor` 方法，支持将聚合计划转换为执行器

## 实现步骤

1. **解析阶段**：
   - 扩展语法解析器，识别聚合函数语法和 GROUP BY、HAVING 子句
   - 构建包含聚合信息的抽象语法树

2. **计划生成阶段**：
   - 从 AST 中提取聚合函数和分组信息
   - 生成包含聚合操作的查询计划

3. **优化阶段**：
   - 实现聚合相关的优化规则
   - 决定聚合操作的执行策略（哈希聚合或排序聚合）

4. **执行阶段**：
   - 实现聚合执行器，支持各种聚合函数
   - 处理分组和聚合计算
   - 支持 HAVING 子句过滤

5. **测试与验证**：
   - 编写单元测试验证各个聚合函数
   - 测试边界情况（空表、NULL 值等）
   - 测试复杂查询（多表连接+聚合+过滤）

## 注意事项

- 聚合函数可能需要处理 NULL 值的情况
- GROUP BY 子句要考虑多列分组的情况
- 需要确保聚合操作的执行效率，特别是在大数据量下
- HAVING 子句中可能包含聚合函数，需要在聚合后执行过滤
- 聚合结果的类型可能与输入列不同（如 COUNT 总是返回整数）
