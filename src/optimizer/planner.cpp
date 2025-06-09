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
 * 搜索策略：
 * 1. 只考虑等值条件(OP_EQ)的列作为可能的索引列
 * 2. 只有当这些列组合起来正好匹配某个索引时才使用索引
 * 3. 不会自动调整WHERE条件的顺序来匹配索引
 */
bool Planner::get_index_cols(std::string tab_name, std::vector<Condition> curr_conds, std::vector<std::string>& index_col_names) 
{
    index_col_names.clear();    //清空输出参数
    // 遍历所有条件，找出所有对应表的等值条件的列
    for(auto& cond: curr_conds) 
    {
        // 判断条件是否是等值条件(右侧是值而非列)且左侧列属于当前表
        //cond.is_rhs_val——条件右边是值而不是列
        //cond.op == OP_EQ——操作符是等值比较
        //cond.lhs_col.tab_name.compare(tab_name) == 0——左边的列属于当前正在检查的表
        if(cond.is_rhs_val && cond.op == OP_EQ && cond.lhs_col.tab_name.compare(tab_name) == 0)
            index_col_names.push_back(cond.lhs_col.col_name); // 添加到可能的索引列
    }
    // 检查表中是否有与这些列匹配的索引
    TabMeta& tab = sm_manager_->db_.get_table(tab_name);
    //检查——找到的这些可能成为索引的列——在表中是否构成了一个索引
    if(tab.is_index(index_col_names)) return true;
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
    //遍历原始条件集合
    auto it = conds.begin();
    while (it != conds.end()) {
        // 判断条件是否与目标表相关
        //情况1：条件的左列属于目标表且右边是值——将表内某一列的数据与一个固定常数值比较
        //tab_names.compare(it->lhs_col.tab_name) == 0——检查左列是否属于目标表
        //it->is_rhs_val——检查右边是否是值
        //情况2：条件的左右列属于同一表——将同一表内不同列间的数据进行比较
        //it->lhs_col.tab_name.compare(it->rhs_col.tab_name) == 0——检查左右列是否同表
        if ((tab_names.compare(it->lhs_col.tab_name) == 0 && it->is_rhs_val) || // 表的列与常量值的比较
            (it->lhs_col.tab_name.compare(it->rhs_col.tab_name) == 0)) {         // 同一表中列与列的比较
            solved_conds.emplace_back(std::move(*it)); // 添加到结果集
            it = conds.erase(it);                      // 从原条件集合中移除
        } else {
            it++;                                      // 继续检查下一个条件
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
    //当前节点是扫描节点——叶子节点，只需要判断条件的左侧或右侧是否属于当前节点，如果有匹配则可以下推
    if(auto x = std::dynamic_pointer_cast<ScanPlan>(plan))
    {
        // 检查条件是否可以应用于当前表
        //条件左侧列属于当前扫描表——左侧匹配，状态码为1
        if(x->tab_name_.compare(cond->lhs_col.tab_name) == 0) 
        {
            return 1; // 条件左侧列可以应用于此表
        } 
        //条件右侧列属于当前扫描表——右侧匹配，状态码为2
        else if(x->tab_name_.compare(cond->rhs_col.tab_name) == 0)
        {
            return 2; // 条件右侧列可以应用于此表
        } 
        //条件两侧的列均不属于当前扫描表——无法下推
        else 
        {
            return 0; // 条件不适用于此表
        }
    }
    // 连接计划节点
    //当前节点是连接节点——非叶子节点，左儿子为连接节点，右儿子为扫描节点
    else if(auto x = std::dynamic_pointer_cast<JoinPlan>(plan))
    {
        // 尝试下推到左子树——优先下推到左子树，可能下推的深度更深
        int left_res = push_conds(cond, x->left_);
        // 条件已经下推到左子节点
        if(left_res == 3)
        {
            return 3;
        }
        // 尝试下推到右子树
        int right_res = push_conds(cond, x->right_);
        // 条件已经下推到右子节点
        if(right_res == 3)
        {
            return 3;
        }
        // 左子节点或右子节点有一个没有匹配到条件的列
        //[Join]
        // ├─ [Scan: employees]
        // └─ [Scan: departments]
        // 条件：employees.salary > 50000
        //递归左子树时返回了1，递归右子树时返回了0
        //回到原函数时，将返回1+0=1
        if(left_res == 0 || right_res == 0) 
        {
            return left_res + right_res; // 返回状态码组合
        }
        // 左子节点匹配到条件的右边，需要调整条件
        //两侧的子树都匹配上，且左子树匹配上了条件右侧
        //将条件两侧交换，并且直接应用到当前连接节点，返回3
        if(left_res == 2) 
        {
            // 定义操作符交换规则，例如 a<b 变为 b>a
            std::map<CompOp, CompOp> swap_op = 
            {
                {OP_EQ, OP_EQ}, // a = b  -> b = a
                {OP_NE, OP_NE}, // a != b -> b != a
                {OP_LT, OP_GT}, // a < b  -> b > a
                {OP_GT, OP_LT}, // a > b  -> b < a
                {OP_LE, OP_GE}, // a <= b -> b >= a
                {OP_GE, OP_LE}, // a >= b -> b <= a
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
        //扫描计划是否与目标表名匹配
        if(x->tab_name_.compare(table) == 0)
        {
            //找到匹配的计划立即返回
            scantbl[i] = 1; // 标记该表已处理
            joined_tables.emplace_back(x->tab_name_); // 添加到已处理表列表
            return plans[i]; // 返回对应的扫描计划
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
//修改后——先进行简单的下推，再进行连接顺序优化，再次进行下推
/**
 * @brief 查询语句的逻辑优化
 * 
 * @param query 待优化的查询
 * @param context 执行上下文
 * @return 逻辑优化后的查询
 * 
 * 实现以下优化策略：
 * 1. 选择下推：将过滤条件尽可能下推到靠近数据源的节点
 * 2. 投影下推：将投影操作尽可能下推到靠近数据源的节点
 * 3. 连接顺序优化：基于表基数估计选择最优的连接顺序
 * 
 * 优化流程：
 * 1. 第一次下推优化（选择和投影）
 * 2. 连接顺序优化
 * 3. 第二次下推优化（选择和投影）
 */
std::shared_ptr<Query> Planner::logical_optimization(std::shared_ptr<Query> query, Context* context) {
    // 1. 第一次下推优化（选择和投影）
    push_down_optimization(query);
    
    // 2. 连接顺序优化（仅对多表连接查询）
    if (query->tables.size() > 1) {
        optimize_join_order(query);
    }
    
    // 3. 第二次下推优化（选择和投影）
    push_down_optimization(query);
    
    return query;
}

/**
 * @brief 选择和投影下推优化
 * 
 * @param query 待优化的查询
 * 
 * 实现策略：
 * 1. 选择下推：将WHERE条件中与单表相关的条件下推到对应的表扫描节点
 * 2. 投影下推：仅保留查询中实际需要的列
 */
void Planner::push_down_optimization(std::shared_ptr<Query> query) 
{
    // 1. 选择下推
    // 提取与每个表相关的条件
    for (auto& table : query->tables) {
        // 从全局条件中提取与该表相关的条件
        auto table_conds = pop_conds(query->conds, table);
        
        // 将这些条件添加到表的局部条件中
        for (auto& cond : table_conds) {
            query->table_conds[table].push_back(cond);
        }
    }

    // 2. 投影下推
    // 收集查询中实际需要的列
    if (auto select = std::dynamic_pointer_cast<ast::SelectStmt>(query->parse)) {
        // 处理SELECT子句中的列
        for (auto& bound_expr : select->select_list) {
            // 处理聚合函数或直接引用列
            if (auto col = std::dynamic_pointer_cast<ast::Col>(bound_expr->col)) {
                // 如果是简单列，添加到needed_cols
                TabCol needed_col;
                needed_col.tab_name = col->tab_name.empty() ? query->tables[0] : col->tab_name;
                needed_col.col_name = col->col_name;
                query->needed_cols.push_back(needed_col);
            }
            // 如果是聚合表达式，添加相应的列
            else if (auto bound_expr_cast = std::dynamic_pointer_cast<ast::BoundExpr>(bound_expr)) {
                // 聚合表达式涉及的列也需要收集
                if (auto col = std::dynamic_pointer_cast<ast::Col>(bound_expr_cast->col)) {
                    TabCol needed_col;
                    needed_col.tab_name = col->tab_name.empty() ? query->tables[0] : col->tab_name;
                    needed_col.col_name = col->col_name;
                    query->needed_cols.push_back(needed_col);
                }
            }
            // 其他聚合类型 
            //TODO
        }
        
        // 处理WHERE子句中的列（选择下推后需要这些列）
        for (auto& cond : select->conds) {
            // 处理条件中的左侧列
            if (auto col = std::dynamic_pointer_cast<ast::Col>(cond->lhs)) {
                TabCol needed_col;
                needed_col.tab_name = col->tab_name.empty() ? query->tables[0] : col->tab_name;
                needed_col.col_name = col->col_name;
                query->needed_cols.push_back(needed_col);
            }
            
            // 处理条件中的右侧列（如果右侧是列）
            if (auto col = std::dynamic_pointer_cast<ast::Col>(cond->rhs)) {
                TabCol needed_col;
                needed_col.tab_name = col->tab_name.empty() ? query->tables[0] : col->tab_name;
                needed_col.col_name = col->col_name;
                query->needed_cols.push_back(needed_col);
            }
        }
        
        // 处理GROUP BY子句中的列
        for (auto& group_col : select->group_bys) {
            TabCol needed_col;
            needed_col.tab_name = group_col->tab_name.empty() ? query->tables[0] : group_col->tab_name;
            needed_col.col_name = group_col->col_name;
            query->needed_cols.push_back(needed_col);
        }

        // 处理HAVING子句中的列
        for (auto& having : select->havings) {
            // 如果HAVING中的表达式是列
            if (auto col = std::dynamic_pointer_cast<ast::Col>(having->lhs->col)) {
                TabCol needed_col;
                needed_col.tab_name = col->tab_name.empty() ? query->tables[0] : col->tab_name;
                needed_col.col_name = col->col_name;
                query->needed_cols.push_back(needed_col);
            }
            // 如果HAVING中的右侧是列
            if (auto col = std::dynamic_pointer_cast<ast::Col>(having->rhs)) {
                TabCol needed_col;
                needed_col.tab_name = col->tab_name.empty() ? query->tables[0] : col->tab_name;
                needed_col.col_name = col->col_name;
                query->needed_cols.push_back(needed_col);
            }
        }

        // 处理ORDER BY子句中的列
        for (auto& order : select->order->cols) {
            TabCol needed_col;
            needed_col.tab_name = order->tab_name.empty() ? query->tables[0] : order->tab_name;
            needed_col.col_name = order->col_name;
            query->needed_cols.push_back(needed_col);
        }
    }  
}

/**
 * @brief 连接顺序优化
 * 
 * @param query 待优化的查询
 * 
 * 实现策略：
 * 1. 使用贪心算法选择连接顺序
 * 2. 首先选择基数最小的两个表作为初始连接
 * 3. 之后每次从剩余表中选择一个表加入，使得连接后的中间结果基数最小
 */
void Planner::optimize_join_order(std::shared_ptr<Query> query) 
{
    // 获取表的基数（行数）
    std::unordered_map<std::string, size_t> table_cardinalities;
    for (const auto& table : query->tables) {
        TabMeta& tab = sm_manager_->db_.get_table(table);
        table_cardinalities[table] = tab.get_rows();
    }
    
    // 收集所有连接条件
    std::vector<Condition> join_conds;
    for (const auto& cond : query->conds) {
        // 如果条件涉及两个不同的表，则是连接条件
        if (!cond.is_rhs_val && cond.lhs_col.tab_name != cond.rhs_col.tab_name) {
            join_conds.push_back(cond);
        }
    }
    
    // 贪心算法优化连接顺序
    std::vector<std::string> optimized_tables;
    std::vector<std::string> remaining_tables = query->tables;
    
    // 1. 选择基数最小的两个表作为初始连接
    // 找到基数最小的表
    auto min_it = std::min_element(remaining_tables.begin(), remaining_tables.end(),
        [&](const std::string& a, const std::string& b) {
            return table_cardinalities[a] < table_cardinalities[b];
        });
    std::string first_table = *min_it;
    remaining_tables.erase(min_it);
    optimized_tables.push_back(first_table);
    
    // 找到下一个基数最小的表
    min_it = std::min_element(remaining_tables.begin(), remaining_tables.end(),
        [&](const std::string& a, const std::string& b) {
            return table_cardinalities[a] < table_cardinalities[b];
        });
    std::string second_table = *min_it;
    remaining_tables.erase(min_it);
    optimized_tables.push_back(second_table);
    
    // 2. 逐步添加剩余的表，选择使中间结果最小的连接顺序
    while (!remaining_tables.empty()) {
        double min_cost = std::numeric_limits<double>::max();
        std::string best_table;
        size_t best_pos = 0;
        
        // 尝试将每个剩余表添加到当前连接顺序的不同位置
        for (size_t i = 0; i < remaining_tables.size(); ++i) {
            const auto& candidate = remaining_tables[i];
            
            // 尝试将候选表连接到当前连接顺序的各个位置
            for (size_t j = 1; j <= optimized_tables.size(); ++j) {
                // 临时连接顺序
                std::vector<std::string> temp_order = optimized_tables;
                temp_order.insert(temp_order.begin() + j, candidate);
                
                // 计算连接后的估计基数
                size_t estimated_size = estimate_join_result_size(
                    std::vector<std::string>(temp_order.begin(), temp_order.begin() + j),
                    candidate, join_conds, table_cardinalities);
                
                // 选择使中间结果最小的连接
                if (estimated_size < min_cost) {
                    min_cost = estimated_size;
                    best_table = candidate;
                    best_pos = j;
                }
            }
        }
        
        // 应用最佳连接
        optimized_tables.insert(optimized_tables.begin() + best_pos, best_table);
        remaining_tables.erase(std::find(remaining_tables.begin(), remaining_tables.end(), best_table));
    }
    
    // 更新查询中的表顺序
    query->tables = optimized_tables;
}

//辅助函数——估算连接结果
size_t Planner::estimate_join_result_size(  const std::vector<std::string>& joined_tables, 
                                            const std::string& new_table,
                                            const std::vector<Condition>& join_conds,
                                            const std::unordered_map<std::string, size_t>& table_cardinalities) 
    {
        // 1. 计算当前连接集的基数（简单假设为各表基数的乘积）
        size_t current_size = 1;
        for (const auto& table : joined_tables) {
            current_size *= table_cardinalities.at(table);
        }
        size_t new_table_size = table_cardinalities.at(new_table);
        
        // 2. 查找连接条件的选择性
        double selectivity = 1.0; // 默认选择性
        
        for (const auto& cond : join_conds) {
            bool involves_new_table = (cond.lhs_col.tab_name == new_table || 
                                     (!cond.is_rhs_val && cond.rhs_col.tab_name == new_table));
            bool involves_joined = (std::find(joined_tables.begin(), joined_tables.end(), cond.lhs_col.tab_name) != joined_tables.end() ||
                                  (!cond.is_rhs_val && std::find(joined_tables.begin(), joined_tables.end(), cond.rhs_col.tab_name) != joined_tables.end()));
            
            if (involves_new_table && involves_joined) {
                // 简单假设每个等值连接条件有0.1的选择性
                selectivity *= 0.1;
            }
        }
        
        return current_size * new_table_size * selectivity;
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

    // 处理EXPLAIN
    if (query->is_explain) {
        return generate_explain_plan(plan);
    }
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
JoinType Planner::get_join_type(std::shared_ptr<ast::SelectStmt> x, const std::string& left_table, const std::string& right_table)
{
    if (!x || x->jointree.empty()) {
        return INNER_JOIN;
    }
    
    // 在jointree中查找匹配的连接
    for (const auto& join_expr : x->jointree) {
        if ((join_expr->left == left_table && join_expr->right == right_table) ||
            (join_expr->left == right_table && join_expr->right == left_table)) {
            return join_expr->type;
        }
    }
    
    return INNER_JOIN;
}

/**
 * @brief 生成EXPLAIN计划，格式化输出查询计划树
 * 
 * @param plan 待解释的执行计划
 * @return 包含格式化计划树的ExplainPlan节点
 */
/**
 * @brief 生成EXPLAIN计划，格式化输出查询计划树
 * 
 * @param plan 待解释的执行计划
 * @return 包含格式化计划树的ExplainPlan节点
 */
std::shared_ptr<Plan> Planner::generate_explain_plan(std::shared_ptr<Plan> plan) {
    // 定义递归函数来生成EXPLAIN输出
    std::function<void(std::shared_ptr<Plan>, int, std::vector<std::string>&)> explain_recursive;
    
    // 存储所有输出的行
    std::vector<std::string> output_lines;
    
    // 递归函数实现
    explain_recursive = [&](std::shared_ptr<Plan> node, int indent_level, std::vector<std::string>& lines) {
        // 生成缩进字符串
        std::string indent(indent_level, '\t');
        
        // 处理不同类型的节点
        if (auto scan_plan = std::dynamic_pointer_cast<ScanPlan>(node)) {
            // Scan节点格式: Scan(table=表名)
            std::string line = indent + "Scan(table=" + scan_plan->tab_name_ + ")";
            lines.push_back(line);
        }
        else if (auto join_plan = std::dynamic_pointer_cast<JoinPlan>(node)) {
            // Join节点格式: Join(tables=[表名1,表名2,...],condition=[条件1,条件2,...])
            
            // 收集所有表名
            std::set<std::string> tables;
            collect_tables(join_plan, tables);
            
            // 对表名排序
            std::vector<std::string> sorted_tables(tables.begin(), tables.end());
            std::sort(sorted_tables.begin(), sorted_tables.end());
            
            // 对条件排序
            std::vector<Condition> sorted_conds = join_plan->conds_;
            std::sort(sorted_conds.begin(), sorted_conds.end(), 
                [](const Condition& a, const Condition& b) {
                    return condition_to_string(a) < condition_to_string(b);
                });
            
            // 构建条件字符串
            std::string cond_str;
            for (size_t i = 0; i < sorted_conds.size(); ++i) {
                if (i > 0) cond_str += ",";
                cond_str += condition_to_string(sorted_conds[i]);
            }
            
            std::string line = indent + "Join(tables=[" + join_strings(sorted_tables, ",") + 
                              "],condition=[" + cond_str + "])";
            lines.push_back(line);
            
            // 递归处理子节点
            explain_recursive(join_plan->left_, indent_level + 1, lines);
            explain_recursive(join_plan->right_, indent_level + 1, lines);
        }
        else if (auto proj_plan = std::dynamic_pointer_cast<ProjectionPlan>(node)) {
            // Project节点格式: Project(columns=[表名.列名1,表名.列名2,...]) 或 Project(columns=[*])
            
            std::string columns_str;
            if (proj_plan->sel_cols_.empty()) {
                columns_str = "*";
            } else {
                // 转换列名为字符串并排序
                std::vector<std::string> col_strs;
                for (const auto& col : proj_plan->sel_cols_) {
                    col_strs.push_back(col.tab_name + "." + col.col_name);
                }
                std::sort(col_strs.begin(), col_strs.end());
                columns_str = join_strings(col_strs, ",");
            }
            
            std::string line = indent + "Project(columns=[" + columns_str + "])";
            lines.push_back(line);
            
            // 递归处理子节点
            explain_recursive(proj_plan->subplan_, indent_level + 1, lines);
        }
        else if (auto dml_plan = std::dynamic_pointer_cast<DMLPlan>(node)) {
            // 对于DMLPlan，我们只需要处理它的子计划
            if (dml_plan->subplan_) {
                explain_recursive(dml_plan->subplan_, indent_level, lines);
            }
        }
        else if (auto filter_plan = std::dynamic_pointer_cast<ScanPlan>(node)) {
            // Filter节点实际上使用ScanPlan的conds_来表示过滤条件
            
            // 对条件排序
            std::vector<Condition> sorted_conds = filter_plan->conds_;
            std::sort(sorted_conds.begin(), sorted_conds.end(), 
                [](const Condition& a, const Condition& b) {
                    return condition_to_string(a) < condition_to_string(b);
                });
            
            // 构建条件字符串
            std::string cond_str;
            for (size_t i = 0; i < sorted_conds.size(); ++i) {
                if (i > 0) cond_str += ",";
                cond_str += condition_to_string(sorted_conds[i]);
            }
            
            std::string line = indent + "Filter(condition=[" + cond_str + "])";
            lines.push_back(line);
            
            // 递归处理子节点（如果有）
            if (auto scan_plan = std::dynamic_pointer_cast<ScanPlan>(node)) {
                std::string scan_line = indent + "\tScan(table=" + scan_plan->tab_name_ + ")";
                lines.push_back(scan_line);
            }
        }
    };
    
    // 开始递归处理
    explain_recursive(plan, 0, output_lines);
    
    // 将输出打印到上下文或返回
    // 这里简单地将输出打印到标准输出
    for (const auto& line : output_lines) {
        std::cout << line << std::endl;
    }
    
    // 返回原始计划，因为我们只是解释而不是修改它
    return plan;
}

// 辅助函数：收集Join节点下的所有表名
void collect_tables(std::shared_ptr<JoinPlan> plan, std::set<std::string>& tables) {
    if (auto left_scan = std::dynamic_pointer_cast<ScanPlan>(plan->left_)) {
        tables.insert(left_scan->tab_name_);
    } else if (auto left_join = std::dynamic_pointer_cast<JoinPlan>(plan->left_)) {
        collect_tables(left_join, tables);
    }
    
    if (auto right_scan = std::dynamic_pointer_cast<ScanPlan>(plan->right_)) {
        tables.insert(right_scan->tab_name_);
    } else if (auto right_join = std::dynamic_pointer_cast<JoinPlan>(plan->right_)) {
        collect_tables(right_join, tables);
    }
}

// 辅助函数：将条件转换为字符串
std::string condition_to_string(const Condition& cond) {
    std::string op_str;
    switch (cond.op) {
        case OP_EQ: op_str = "="; break;
        case OP_NE: op_str = "!="; break;
        case OP_LT: op_str = "<"; break;
        case OP_GT: op_str = ">"; break;
        case OP_LE: op_str = "<="; break;
        case OP_GE: op_str = ">="; break;
        default: op_str = "?"; break;
    }
    
    std::string lhs = cond.lhs_col.tab_name + "." + cond.lhs_col.col_name;
    std::string rhs;
    
    if (cond.is_rhs_val) {
        rhs = cond.rhs_val.to_string();
    } else {
        rhs = cond.rhs_col.tab_name + "." + cond.rhs_col.col_name;
    }
    
    return lhs + op_str + rhs;
}

// 辅助函数：连接字符串列表
std::string join_strings(const std::vector<std::string>& strings, const std::string& delimiter) {
    std::string result;
    for (size_t i = 0; i < strings.size(); ++i) {
        if (i > 0) {
            result += delimiter;
        }
        result += strings[i];
    }
    return result;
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
{   //将SQL查询语句转换为可执行的查询计划树
    
    auto x = std::dynamic_pointer_cast<ast::SelectStmt>(query->parse);
    std::vector<std::string> tables = query->tables;    //获取查询中涉及的所有表名
    
    // 为每个表生成扫描计划
    std::vector<std::shared_ptr<Plan>> table_scan_executors(tables.size());
    //对于查询中涉及到的每个表
    // 提取与该表相关的条件——pop_conds
    // 检查该表是否有可用索引——get_index_cols
    // 根据索引情况选择顺序扫描/索引扫描
    // 创建表对应的ScanPlan对象，赋给对应的扫描计划项table_scan_executors
    for (size_t i = 0; i < tables.size(); i++) {
        // 提取与当前表相关的条件
        auto curr_conds = pop_conds(query->conds, tables[i]);
        
        // 检查是否可以使用索引
        std::vector<std::string> index_col_names;
        bool index_exist = get_index_cols(tables[i], curr_conds, index_col_names);
        
        // 创建扫描计划
        std::shared_ptr<Plan> scan_plan;
        if (index_exist == false) {
            scan_plan = std::make_shared<ScanPlan>(T_SeqScan, sm_manager_, tables[i], curr_conds, index_col_names);
        } else {
            scan_plan = std::make_shared<ScanPlan>(T_IndexScan, sm_manager_, tables[i], curr_conds, index_col_names);
        }
        
        table_scan_executors[i] = scan_plan;
    }
    
    // 只有一个表，不需要join
    // 单表查询——该表的扫描计划就是SQL查询语句对应的扫描计划
    if(tables.size() == 1)
    {
        return table_scan_executors[0];
    }
    
    // 获取where条件
    auto conds = std::move(query->conds);   // 将查询条件移动到局部变量conds
    std::shared_ptr<Plan> table_join_executors; // 连接计划指针
    
    // 记录表是否已处理
    int scantbl[tables.size()];
    for(size_t i = 0; i < tables.size(); i++)
    {
        scantbl[i] = -1;
    }
    
    // 处理连接条件
    if(conds.size() >= 1)
    {
        // 有连接条件

        // 根据连接条件，生成第一层join
        std::vector<std::string> joined_tables(tables.size());
        // 遍历查询条件，创建第一个连接节点
        auto it = conds.begin();
        while (it != conds.end()) {            // 获取连接的左右表
            std::shared_ptr<Plan> left, right;
            //选择指定表的扫描计划计划
            //左——当前条件的左列
            //右——当前条件的右列
            left = pop_scan(scantbl, it->lhs_col.tab_name, joined_tables, table_scan_executors);
            right = pop_scan(scantbl, it->rhs_col.tab_name, joined_tables, table_scan_executors);
            std::vector<Condition> join_conds{*it};
            
            // 获取连接类型
            JoinType join_type = get_join_type(x, it->lhs_col.tab_name, it->rhs_col.tab_name);
            
            // 根据连接类型生成相应的计划
            if (join_type == SEMI_JOIN) {
                table_join_executors = std::make_shared<JoinPlan>(T_SemiJoin, std::move(left), std::move(right), join_conds, join_type);
            }
            // 判断使用哪种join方式
            else if(enable_nestedloop_join && enable_sortmerge_join) {
                // 默认nested loop join
                // 可以根据表大小、连接条件类型等因素来智能选择连接算法
                table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(left), std::move(right), join_conds, join_type);
            } else if(enable_nestedloop_join) {
                table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(left), std::move(right), join_conds, join_type);            } else if(enable_sortmerge_join) {
                table_join_executors = std::make_shared<JoinPlan>(T_SortMerge, std::move(left), std::move(right), join_conds, join_type);
            } else {
                // 没有可用的连接算法
                throw RMDBError("No join executor selected!");
            }

            it = conds.erase(it);
            break;
        }
        
        // 根据剩余的连接条件，生成第2-n层join
        it = conds.begin();
        while (it != conds.end()) {
            // 获取要连接的表
            std::shared_ptr<Plan> left_need_to_join_executors = nullptr;
            std::shared_ptr<Plan> right_need_to_join_executors = nullptr;
            bool isneedreverse = false;
            
            // 检查左侧表是否已处理
            if (std::find(joined_tables.begin(), joined_tables.end(), it->lhs_col.tab_name) == joined_tables.end()) {
                left_need_to_join_executors = pop_scan(scantbl, it->lhs_col.tab_name, joined_tables, table_scan_executors);
            }
            // 检查右侧表是否已处理
            if (std::find(joined_tables.begin(), joined_tables.end(), it->rhs_col.tab_name) == joined_tables.end()) {
                right_need_to_join_executors = pop_scan(scantbl, it->rhs_col.tab_name, joined_tables, table_scan_executors);
                isneedreverse = true;
            }            // 左右两侧都是新表
            if(left_need_to_join_executors != nullptr && right_need_to_join_executors != nullptr) 
            {
                std::vector<Condition> join_conds{*it};
                // 获取连接类型
                JoinType join_type = get_join_type(x, it->lhs_col.tab_name, it->rhs_col.tab_name);
                
                // 先连接两个新表
                PlanTag plan_tag = (join_type == SEMI_JOIN) ? T_SemiJoin : T_NestLoop;
                std::shared_ptr<Plan> temp_join_executors = std::make_shared<JoinPlan>(plan_tag, std::move(left_need_to_join_executors),std::move(right_need_to_join_executors), join_conds, join_type);
                // 再与已有的连接结果连接
                table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(temp_join_executors), std::move(table_join_executors),std::vector<Condition>(), INNER_JOIN);
            }            // 只有一侧是新表
            else if(left_need_to_join_executors != nullptr || right_need_to_join_executors != nullptr) 
            {
                // 如果需要交换条件左右两边
                if(isneedreverse) {
                    std::map<CompOp, CompOp> swap_op = {
                        {OP_EQ, OP_EQ}, {OP_NE, OP_NE}, {OP_LT, OP_GT}, {OP_GT, OP_LT}, {OP_LE, OP_GE}, {OP_GE, OP_LE},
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
                table_join_executors = std::make_shared<JoinPlan>(plan_tag, std::move(left_need_to_join_executors), std::move(table_join_executors), join_conds, join_type);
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
        if(scantbl[i] == -1) 
        {
            table_join_executors = std::make_shared<JoinPlan>(T_NestLoop, std::move(table_scan_executors[i]), std::move(table_join_executors), std::vector<Condition>());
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
    if(!x->has_sort || query->sort_bys.empty()) {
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
        plannerRoot = std::make_shared<AggregatePlan>(T_Aggregate, std::move(plannerRoot), query->cols,query->agg_types, query->group_bys, query->havings);
    }

    plannerRoot = std::make_shared<ProjectionPlan>(T_Projection, std::move(plannerRoot),
        std::move(sel_cols), std::move(query->alias));
    //TODO
        // plannerRoot = std::make_shared<ProjectionPlan>(T_Projection, std::move(plannerRoot),
    //     std::move(query->cols), std::move(query->alias));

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
    // DDL语句（CREATE/DROP TABLE/INDEX）：直接生成执行计划（DDLPlan）
    // DML语句（INSERT/DELETE/UPDATE）：生成扫描计划 + DML操作节点
    // SELECT语句：进入完整的优化流程（generate_select_plan）
    //  逻辑优化——投影下推，连接顺序优化
    //  物理优化——make_one_rel（扫描和多表连接处理），处理EXPLAIN
    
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
                    .len = sv_col_def->type_len->len
                };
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
        {  // 该表没有索引
            index_col_names.clear();
            table_scan_executors = 
                std::make_shared<ScanPlan>(T_SeqScan, sm_manager_, x->tab_name, query->conds, index_col_names);
        } 
        else 
        {  // 存在索引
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
        {  // 该表没有索引
            index_col_names.clear();
            table_scan_executors = 
                std::make_shared<ScanPlan>(T_SeqScan, sm_manager_, x->tab_name, query->conds, index_col_names);
        } 
        else 
        {  // 存在索引
            table_scan_executors =
                std::make_shared<ScanPlan>(T_IndexScan, sm_manager_, x->tab_name, query->conds, index_col_names);
        }
        plannerRoot = std::make_shared<DMLPlan>(T_Update, table_scan_executors, x->tab_name,
                                                     std::vector<Value>(), query->conds, 
                                                     query->set_clauses);
    } 
    else if (auto x = std::dynamic_pointer_cast<ast::SelectStmt>(query->parse)) 
    {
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