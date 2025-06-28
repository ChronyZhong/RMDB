/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "planner.h"

#include <memory>
#include <set>

#include "execution/executor_delete.h"
#include "execution/executor_index_scan.h"
#include "execution/executor_insert.h"
#include "execution/executor_nestedloop_join.h"
#include "execution/executor_semi_join.h"
#include "execution/executor_projection.h"
#include "execution/executor_seq_scan.h"
#include "execution/executor_update.h"
#include "index/ix.h"
#include "record_printer.h"

/**
 * @brief 检查表是否有可用的索引列
 *
 * @param tab_name 表名
 * @param curr_conds 当前的查询条件
 * @param index_col_names 如果找到匹配的索引，将索引列名填入此参数
 * @return 如果找到匹配的索引返回true，否则返回false
 *
 * 索引使用规则（最左匹配原则）：
 * 1. 从索引的第一列开始，按顺序连续匹配查询条件
 * 2. 支持等值条件(=)和范围条件(<, <=, >, >=)
 * 3. 允许任意列使用范围条件，不限制后续列的匹配
 * 4. 缺少某一列的条件时，停止匹配
 * 
 * 示例(索引为id, name, score)：
 * - where id = 1 and name = 'abcd' and score = 99.0   ✓ (匹配3列)
 * - where id = 1 and name = 'abcd' and score > 90.0   ✓ (匹配3列)
 * - where id > 1 and name = 'abcd' and score > 90.0   ✓ (匹配3列，前面列也可以是范围)
 * - where id = 1 and name = 'abcd'                    ✓ (匹配2列)
 * - where id > 1                                      ✓ (匹配1列)
 */
bool Planner::get_index_cols(std::string tab_name, std::vector<Condition> curr_conds, std::vector<std::string> &index_col_names)
{
    index_col_names.clear();
    
    // 获取表元数据
    TabMeta &tab = sm_manager_->db_.get_table(tab_name);
    
    // 收集所有有效条件的列名（等值和范围条件）
    std::map<std::string, bool> condition_cols; // col_name -> is_equality
    for (auto &cond : curr_conds)
    {
        // 条件必须是右侧为值，左侧为当前表的列
        if (cond.is_rhs_val && 
            cond.lhs_col.tab_name.compare(tab_name) == 0)
        {
            // 支持等值和范围条件
            if (cond.op == OP_EQ || cond.op == OP_LT || cond.op == OP_LE || 
                cond.op == OP_GT || cond.op == OP_GE)
            {
                condition_cols[cond.lhs_col.col_name] = (cond.op == OP_EQ);
            }
        }
    }
    
    if (condition_cols.empty())
    {
        return false;
    }
    
    // 寻找最佳索引：支持最左匹配原则
    std::vector<std::string> best_index_cols;
    int best_match_length = 0;
    
    for (const auto &index : tab.indexes)
    {
        if (index.cols.empty()) continue;
        
        // 从索引第一列开始，检查连续匹配的长度
        std::vector<std::string> matched_cols;
        
        for (size_t i = 0; i < index.cols.size(); ++i)
        {
            const std::string &col_name = index.cols[i].name;
            
            if (condition_cols.find(col_name) != condition_cols.end())
            {
                matched_cols.push_back(col_name);
                // 允许范围条件，继续匹配后续列
            }
            else
            {
                // 缺少当前列的条件，停止匹配
                break;
            }
        }
        
        // 选择匹配长度最长的索引
        if (matched_cols.size() > best_match_length)
        {
            best_match_length = matched_cols.size();
            best_index_cols = matched_cols;
        }
    }
    
    // 如果找到合适的索引
    if (best_match_length > 0)
    {
        index_col_names = best_index_cols;
        return true;
    }
    
    return false;
}

/**
 * @brief 从条件集合中提取与特定表相关的条件
 *
 * @param conds 需要处理的条件集合(将从这个集合中移除提取的条件)
 * @param tab_names 目标表名
 * @return 与目标表相关的条件集合
 *
 * 相关条件的判定标准：
 * 1. 条件左侧是来自目标表的列，且右侧是常量值
 * 2. 条件左侧和右侧分别是同一个表中的不同列
 */
std::vector<Condition> pop_conds(std::vector<Condition> &conds, std::string tab_names)
{
    // auto has_tab = [&](const std::string &tab_name) {
    //     return std::find(tab_names.begin(), tab_names.end(), tab_name) != tab_names.end();
    // };
    std::vector<Condition> solved_conds; // 存储提取出的条件
    auto it = conds.begin();
    while (it != conds.end())
    {
        // 判断条件是否与目标表相关
        if ((tab_names.compare(it->lhs_col.tab_name) == 0 && it->is_rhs_val) || // 表的列与常量值的比较
            (it->lhs_col.tab_name.compare(it->rhs_col.tab_name) == 0))
        {                                              // 同一表中列与列的比较
            solved_conds.emplace_back(std::move(*it)); // 添加到结果集
            it = conds.erase(it);                      // 从原条件集合中移除
        }
        else
        {
            it++; // 继续检查下一个条件
        }
    }
    return solved_conds;
}

/**
 * @brief 下推条件到查询计划树
 *
 * @param cond 待下推的条件
 * @param plan 查询计划节点
 * @return 条件下推的结果状态码
 *      0: 条件无法下推到任何表
 *      1: 条件左侧列可以下推到表
 *      2: 条件右侧列可以下推到表
 *      3: 条件已成功下推
 *
 * 这是一个递归函数，遍历查询计划树并尝试将条件下推到最优位置
 */
int push_conds(Condition *cond, std::shared_ptr<Plan> plan)
{
    // 扫描计划节点
    if (auto x = std::dynamic_pointer_cast<ScanPlan>(plan))
    {
        // 检查条件是否可以应用于当前表
        if (x->tab_name_.compare(cond->lhs_col.tab_name) == 0)
        {
            return 1; // 条件左侧列可以应用于此表
        }
        else if (x->tab_name_.compare(cond->rhs_col.tab_name) == 0)
        {
            return 2; // 条件右侧列可以应用于此表
        }
        else
        {
            return 0; // 条件不适用于此表
        }
    }
    // 连接计划节点
    else if (auto x = std::dynamic_pointer_cast<JoinPlan>(plan))
    {
        // 尝试下推到左子树
        int left_res = push_conds(cond, x->left_);
        // 条件已经下推到左子节点
        if (left_res == 3)
        {
            return 3;
        }
        // 尝试下推到右子树
        int right_res = push_conds(cond, x->right_);
        // 条件已经下推到右子节点
        if (right_res == 3)
        {
            return 3;
        }
        // 左子节点或右子节点有一个没有匹配到条件的列
        if (left_res == 0 || right_res == 0)
        {
            return left_res + right_res; // 返回状态码组合
        }
        // 左子节点匹配到条件的右边，需要调整条件
        if (left_res == 2)
        {
            // 定义操作符交换规则，例如 a<b 变为 b>a
            std::map<CompOp, CompOp> swap_op =
                {
                    {OP_EQ, OP_EQ},
                    {OP_NE, OP_NE},
                    {OP_LT, OP_GT},
                    {OP_GT, OP_LT},
                    {OP_LE, OP_GE},
                    {OP_GE, OP_LE},
                };
            // 交换条件的左右两边
            std::swap(cond->lhs_col, cond->rhs_col);
            cond->op = swap_op.at(cond->op); // 相应地调整操作符
        }
        // 将条件添加到连接节点
        x->conds_.emplace_back(std::move(*cond));
        return 3; // 条件已成功下推
    }
    return false;
}

/**
 * @brief 从待处理表列表中选择指定表的扫描计划
 *
 * @param scantbl 记录表是否已处理的数组
 * @param table 目标表名
 * @param joined_tables 已处理的表名列表
 * @param plans 所有表的扫描计划列表
 * @return 目标表的扫描计划，如果未找到则返回nullptr
 */
std::shared_ptr<Plan> pop_scan(int *scantbl, std::string table, std::vector<std::string> &joined_tables,
                               std::vector<std::shared_ptr<Plan>> plans)
{
    // 遍历所有扫描计划，找到匹配表名的计划
    for (size_t i = 0; i < plans.size(); i++)
    {
        auto x = std::dynamic_pointer_cast<ScanPlan>(plans[i]);
        if (x->tab_name_.compare(table) == 0)
        {
            scantbl[i] = 1;                           // 标记该表已处理
            joined_tables.emplace_back(x->tab_name_); // 添加到已处理表列表
            return plans[i];                          // 返回对应的扫描计划
        }
    }
    return nullptr; // 未找到匹配的扫描计划
}

/**
 * @brief 查询语句的逻辑优化
 *
 * @param query 待优化的查询
 * @param context 执行上下文
 * @return 逻辑优化后的查询
 *
 * 此函数目前尚未实现具体的逻辑优化规则，
 * 可以实现的优化包括谓词下推、连接重排序、投影下推等
 */
std::shared_ptr<Query> Planner::logical_optimization(std::shared_ptr<Query> query, Context *context)
{
    // TODO 实现逻辑优化规则
    //  此处可以实现例如：谓词下推、连接重排序、投影下推等逻辑优化规则

    return query; // 目前直接返回原查询，无优化
}

/**
 * @brief 查询语句的物理优化
 *
 * @param query 待优化的查询
 * @param context 执行上下文
 * @return 物理优化后的执行计划
 *
 * 物理优化主要涉及选择具体的物理算子实现和执行策略
 */
std::shared_ptr<Plan> Planner::physical_optimization(std::shared_ptr<Query> query, Context *context)
{
    // 生成基本的关系代数执行计划
    std::shared_ptr<Plan> plan = make_one_rel(query);

    // 其他物理优化
    // 可以在这里添加其他物理优化策略，例如：
    // - 访问路径选择（顺序扫描 vs 索引扫描）
    // - 连接算法选择（嵌套循环、排序合并、哈希连接等）
    // - 物理操作符实现选择

    // 处理ORDER BY子句，生成排序计划
    plan = generate_sort_plan(query, std::move(plan));

    return plan;
}

/**
 * @brief 获取指定表的连接类型
 *
 * @param x SelectStmt AST节点
 * @param left_table 左表名
 * @param right_table 右表名
 * @return JoinType 连接类型，如果未找到则返回INNER_JOIN
 */
JoinType Planner::get_join_type(std::shared_ptr<ast::SelectStmt> x, const std::string &left_table, const std::string &right_table)
{
    if (!x || x->jointree.empty())
    {
        return INNER_JOIN;
    }

    // 在jointree中查找匹配的连接
    for (const auto &join_expr : x->jointree)
    {
        if ((join_expr->left == left_table && join_expr->right == right_table) ||
            (join_expr->left == right_table && join_expr->right == left_table))
        {
            return join_expr->type;
        }
    }

    return INNER_JOIN;
}

/**
 * @brief 生成关系代数执行计划
 *
 * @param query 查询语句
 * @return 关系代数执行计划
 *
 * 函数执行以下步骤：
 * 1. 为每个表生成扫描计划（顺序扫描或索引扫描）
 * 2. 根据连接条件生成连接执行计划树
 */
std::shared_ptr<Plan> Planner::make_one_rel(std::shared_ptr<Query> query)
{
    auto x = std::dynamic_pointer_cast<ast::SelectStmt>(query->parse);
    std::vector<std::string> tables = query->tables;

    // 为每个表生成扫描计划
    std::vector<std::shared_ptr<Plan>> table_scan_executors(tables.size());
    for (size_t i = 0; i < tables.size(); i++)
    {
        // 提取与当前表相关的条件
        auto curr_conds = pop_conds(query->conds, tables[i]);

        // 检查是否可以使用索引
        std::vector<std::string> index_col_names;
        bool index_exist = get_index_cols(tables[i], curr_conds, index_col_names);

        if (index_exist == false)
        { // 该表没有索引，使用顺序扫描
            index_col_names.clear();
            table_scan_executors[i] =
                std::make_shared<ScanPlan>(T_SeqScan, sm_manager_, tables[i], curr_conds, index_col_names);
        }
        else
        { // 存在索引，使用索引扫描
            table_scan_executors[i] =
                std::make_shared<ScanPlan>(T_IndexScan, sm_manager_, tables[i], curr_conds, index_col_names);
        }
    }

    // 只有一个表，不需要join
    if (tables.size() == 1)
    {
        return table_scan_executors[0];
    }

    // 获取where条件
    auto conds = std::move(query->conds);
    std::shared_ptr<Plan> table_join_executors;

    // 记录表是否已处理
    int scantbl[tables.size()];
    for (size_t i = 0; i < tables.size(); i++)
    {
        scantbl[i] = -1;
    }

    // 处理连接条件
    if (conds.size() >= 1)
    {
        // 有连接条件

        // 根据连接条件，生成第一层join
        std::vector<std::string> joined_tables(tables.size());
        auto it = conds.begin();
        while (it != conds.end())
        { // 获取连接的左右表
            std::shared_ptr<Plan> left, right;
            left = pop_scan(scantbl, it->lhs_col.tab_name, joined_tables, table_scan_executors);
            right = pop_scan(scantbl, it->rhs_col.tab_name, joined_tables, table_scan_executors);
            std::vector<Condition> join_conds{*it};

            // 获取连接类型
            JoinType join_type = get_join_type(x, it->lhs_col.tab_name, it->rhs_col.tab_name);

            // 根据连接类型生成相应的计划
            if (join_type == SEMI_JOIN)
            {
                table_join_executors = std::make_shared<JoinPlan>(T_SemiJoin, std::move(left), std::move(right), join_conds, join_type);
            }
            // 判断使用哪种join方式
            else if (enable_nestedloop_join && enable_sortmerge_join)
            {
                // 默认nested loop join
                // 可以根据表大小、连接条件类型等因素来智能选择连接算法
                table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(left), std::move(right), join_conds, join_type);
            }
            else if (enable_nestedloop_join)
            {
                table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(left), std::move(right), join_conds, join_type);
            }
            else if (enable_sortmerge_join)
            {
                table_join_executors = std::make_shared<JoinPlan>(T_SortMerge, std::move(left), std::move(right), join_conds, join_type);
            }
            else
            {
                // 没有可用的连接算法
                throw RMDBError("No join executor selected!");
            }

            it = conds.erase(it);
            break;
        }

        // 根据剩余的连接条件，生成第2-n层join
        it = conds.begin();
        while (it != conds.end())
        {
            // 获取要连接的表
            std::shared_ptr<Plan> left_need_to_join_executors = nullptr;
            std::shared_ptr<Plan> right_need_to_join_executors = nullptr;
            bool isneedreverse = false;

            // 检查左侧表是否已处理
            if (std::find(joined_tables.begin(), joined_tables.end(), it->lhs_col.tab_name) == joined_tables.end())
            {
                left_need_to_join_executors = pop_scan(scantbl, it->lhs_col.tab_name, joined_tables, table_scan_executors);
            }
            // 检查右侧表是否已处理
            if (std::find(joined_tables.begin(), joined_tables.end(), it->rhs_col.tab_name) == joined_tables.end())
            {
                right_need_to_join_executors = pop_scan(scantbl, it->rhs_col.tab_name, joined_tables, table_scan_executors);
                isneedreverse = true;
            } // 左右两侧都是新表
            if (left_need_to_join_executors != nullptr && right_need_to_join_executors != nullptr)
            {
                std::vector<Condition> join_conds{*it};
                // 获取连接类型
                JoinType join_type = get_join_type(x, it->lhs_col.tab_name, it->rhs_col.tab_name);

                // 先连接两个新表
                PlanTag plan_tag = (join_type == SEMI_JOIN) ? T_SemiJoin : T_NestLoop;
                std::shared_ptr<Plan> temp_join_executors = std::make_shared<JoinPlan>(plan_tag,
                                                                                       std::move(left_need_to_join_executors),
                                                                                       std::move(right_need_to_join_executors),
                                                                                       join_conds, join_type);
                // 再与已有的连接结果连接
                table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(temp_join_executors),
                                                                  std::move(table_join_executors),
                                                                  std::vector<Condition>(), INNER_JOIN);
            } // 只有一侧是新表
            else if (left_need_to_join_executors != nullptr || right_need_to_join_executors != nullptr)
            {
                // 如果需要交换条件左右两边
                if (isneedreverse)
                {
                    std::map<CompOp, CompOp> swap_op = {
                        {OP_EQ, OP_EQ},
                        {OP_NE, OP_NE},
                        {OP_LT, OP_GT},
                        {OP_GT, OP_LT},
                        {OP_LE, OP_GE},
                        {OP_GE, OP_LE},
                    };
                    std::swap(it->lhs_col, it->rhs_col);
                    it->op = swap_op.at(it->op);
                    left_need_to_join_executors = std::move(right_need_to_join_executors);
                }
                std::vector<Condition> join_conds{*it};

                // 获取连接类型
                JoinType join_type = get_join_type(x, it->lhs_col.tab_name, it->rhs_col.tab_name);
                PlanTag plan_tag = (join_type == SEMI_JOIN) ? T_SemiJoin : T_NestLoop;

                // 与已有的连接结果连接
                table_join_executors = std::make_shared<JoinPlan>(plan_tag, std::move(left_need_to_join_executors),
                                                                  std::move(table_join_executors), join_conds, join_type);
            }
            // 两侧都是已处理的表，将条件下推到连接树
            else
            {
                push_conds(std::move(&(*it)), table_join_executors);
            }
            it = conds.erase(it);
        }
    }
    else // 无连接条件的情况
    {
        table_join_executors = table_scan_executors[0];
        scantbl[0] = 1;
    }

    // 处理剩余未连接的表（笛卡尔积）
    for (size_t i = 0; i < tables.size(); i++)
    {
        if (scantbl[i] == -1)
        {
            table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(table_scan_executors[i]),
                                                              std::move(table_join_executors), std::vector<Condition>());
        }
    }

    return table_join_executors;
}

/**
 * @brief 生成排序执行计划
 *
 * @param query 查询语句
 * @param plan 基础执行计划
 * @return 添加排序操作后的执行计划
 *
 * 如果SQL中有ORDER BY子句，添加一个排序算子
 */
std::shared_ptr<Plan> Planner::generate_sort_plan(std::shared_ptr<Query> query, std::shared_ptr<Plan> plan)
{
    auto x = std::dynamic_pointer_cast<ast::SelectStmt>(query->parse);
    // 如果没有排序子句，直接返回原计划
    if (!x->has_sort || query->sort_bys.empty())
    {
        return plan;
    }

    // 创建多列排序计划
    return std::make_shared<SortPlan>(T_Sort, std::move(plan), query->sort_bys, query->sort_dirs);
}

/**
 * @brief 生成SELECT查询的执行计划
 */
std::shared_ptr<Plan> Planner::generate_select_plan(std::shared_ptr<Query> query, Context *context)
{
    // 逻辑优化
    query = logical_optimization(std::move(query), context);

    // 物理优化
    auto sel_cols = query->cols;
    std::shared_ptr<Plan> plannerRoot = physical_optimization(query, context);

    // 检查是否是聚合语句，有 group 要走聚合
    bool is_agg = !query->group_bys.empty();
    if (!is_agg)
    {
        for (auto &agg_type : query->agg_types)
        {
            if (agg_type != AGG_COL)
            {
                is_agg = true;
                break;
            }
        }
    }

    // 生成聚合计划
    if (is_agg)
    {
        plannerRoot = std::make_shared<AggregatePlan>(T_Aggregate, std::move(plannerRoot), query->cols,
                                                      query->agg_types, query->group_bys, query->havings);
    }

    plannerRoot = std::make_shared<ProjectionPlan>(T_Projection, std::move(plannerRoot),
                                                   std::move(sel_cols), std::move(query->alias));

    return plannerRoot;
}

/**
 * @brief 为各种SQL语句生成执行计划
 *
 * @param query 解析后的查询结构
 * @param context 执行上下文
 * @return 执行计划
 *
 * 根据不同的SQL语句类型，生成对应的执行计划：
 * - CREATE TABLE
 * - DROP TABLE
 * - CREATE INDEX
 * - DROP INDEX
 * - INSERT
 * - DELETE
 * - UPDATE
 * - SELECT
 */
std::shared_ptr<Plan> Planner::do_planner(std::shared_ptr<Query> query, Context *context)
{
    std::shared_ptr<Plan> plannerRoot;
    // 根据SQL语句类型生成不同的执行计划

    // CREATE TABLE语句
    if (auto x = std::dynamic_pointer_cast<ast::CreateTable>(query->parse))
    {
        // 处理表定义
        std::vector<ColDef> col_defs;
        for (auto &field : x->fields)
        {
            if (auto sv_col_def = std::dynamic_pointer_cast<ast::ColDef>(field))
            {
                // 将AST中的列定义转换为执行引擎使用的列定义
                ColDef col_def = {
                    .name = sv_col_def->col_name,
                    .type = interp_sv_type(sv_col_def->type_len->type),
                    .len = sv_col_def->type_len->len};
                col_defs.push_back(col_def);
            }
            else
            {
                throw InternalError("Unexpected field type");
            }
        }
        // 创建DDL计划
        plannerRoot = std::make_shared<DDLPlan>(T_CreateTable, x->tab_name, std::vector<std::string>(), col_defs);
    }
    else if (auto x = std::dynamic_pointer_cast<ast::DropTable>(query->parse))
    {
        // drop table;
        plannerRoot = std::make_shared<DDLPlan>(T_DropTable, x->tab_name, std::vector<std::string>(), std::vector<ColDef>());
    }
    else if (auto x = std::dynamic_pointer_cast<ast::CreateIndex>(query->parse))
    {
        // create index;
        plannerRoot = std::make_shared<DDLPlan>(T_CreateIndex, x->tab_name, x->col_names, std::vector<ColDef>());
    }
    else if (auto x = std::dynamic_pointer_cast<ast::DropIndex>(query->parse))
    {
        // drop index
        plannerRoot = std::make_shared<DDLPlan>(T_DropIndex, x->tab_name, x->col_names, std::vector<ColDef>());
    }
    else if (auto x = std::dynamic_pointer_cast<ast::InsertStmt>(query->parse))
    {
        // insert;
        plannerRoot = std::make_shared<DMLPlan>(T_Insert, std::shared_ptr<Plan>(), x->tab_name,
                                                query->values, std::vector<Condition>(), std::vector<SetClause>());
    }
    else if (auto x = std::dynamic_pointer_cast<ast::DeleteStmt>(query->parse))
    {
        // delete;
        // 生成表扫描方式
        std::shared_ptr<Plan> table_scan_executors;
        // 只有一张表，不需要进行物理优化了
        // int index_no = get_indexNo(x->tab_name, query->conds);
        std::vector<std::string> index_col_names;
        bool index_exist = get_index_cols(x->tab_name, query->conds, index_col_names);

        if (index_exist == false)
        { // 该表没有索引
            index_col_names.clear();
            table_scan_executors =
                std::make_shared<ScanPlan>(T_SeqScan, sm_manager_, x->tab_name, query->conds, index_col_names);
        }
        else
        { // 存在索引
            table_scan_executors =
                std::make_shared<ScanPlan>(T_IndexScan, sm_manager_, x->tab_name, query->conds, index_col_names);
        }

        plannerRoot = std::make_shared<DMLPlan>(T_Delete, table_scan_executors, x->tab_name,
                                                std::vector<Value>(), query->conds, std::vector<SetClause>());
    }
    else if (auto x = std::dynamic_pointer_cast<ast::UpdateStmt>(query->parse))
    {
        // update;
        // 生成表扫描方式
        std::shared_ptr<Plan> table_scan_executors;
        // 只有一张表，不需要进行物理优化了
        // int index_no = get_indexNo(x->tab_name, query->conds);
        std::vector<std::string> index_col_names;
        bool index_exist = get_index_cols(x->tab_name, query->conds, index_col_names);

        if (index_exist == false)
        { // 该表没有索引
            index_col_names.clear();
            table_scan_executors =
                std::make_shared<ScanPlan>(T_SeqScan, sm_manager_, x->tab_name, query->conds, index_col_names);
        }
        else
        { // 存在索引
            table_scan_executors =
                std::make_shared<ScanPlan>(T_IndexScan, sm_manager_, x->tab_name, query->conds, index_col_names);
        }
        plannerRoot = std::make_shared<DMLPlan>(T_Update, table_scan_executors, x->tab_name,
                                                std::vector<Value>(), query->conds,
                                                query->set_clauses);
    }
    else if (auto x = std::dynamic_pointer_cast<ast::SelectStmt>(query->parse))
    {
        // 这个plannerInfo创建后目前没有被使用，可能是为将来扩展准备的
        std::shared_ptr<plannerInfo> root = std::make_shared<plannerInfo>(x);
        // 生成select语句的查询执行计划
        std::shared_ptr<Plan> projection = generate_select_plan(std::move(query), context);
        plannerRoot = std::make_shared<DMLPlan>(T_select, projection, std::string(), std::vector<Value>(),
                                                std::vector<Condition>(), std::vector<SetClause>());
    }
    else
    {
        throw InternalError("Unexpected AST root");
    }
    return plannerRoot;
}