/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#pragma once
#include "execution_defs.h"
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "system/sm.h"

class UpdateExecutor : public AbstractExecutor {
   private:
    TabMeta tab_;
    std::vector<Condition> conds_;
    RmFileHandle *fh_;
    std::vector<Rid> rids_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    SmManager *sm_manager_;

   public:
    UpdateExecutor(SmManager *sm_manager, const std::string &tab_name, std::vector<SetClause> set_clauses,
                   std::vector<Condition> conds, std::vector<Rid> rids, Context *context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        set_clauses_ = set_clauses;
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = conds;
        rids_ = rids;
        context_ = context;
    }
    std::unique_ptr<RmRecord> Next() override {
        // 遍历所有需要更新的记录
        for (const auto &rid : rids_) {
            // 获取原始记录并创建副本用于索引处理
            std::unique_ptr<RmRecord> record = fh_->get_record(rid, context_);
            auto old_record = std::make_unique<RmRecord>(*record);
              // 根据set_clauses_更新记录内容
            for (const auto &set_clause : set_clauses_) {
                // 获取列信息
                auto col = tab_.get_col(set_clause.lhs.col_name);
                
                // 类型兼容性检查和转换
                if (col->type != set_clause.rhs.type) {
                    // 允许 INT 到 FLOAT 的隐式转换
                    if (col->type == TYPE_FLOAT && set_clause.rhs.type == TYPE_INT) {
                        Value float_val;
                        float_val.type = TYPE_FLOAT;
                        float_val.float_val = static_cast<float>(set_clause.rhs.int_val);
                        float_val.init_raw(col->len);
                        memcpy(record->data + col->offset, float_val.raw->data, col->len);
                    } else {
                        throw IncompatibleTypeError(coltype2str(col->type), coltype2str(set_clause.rhs.type));
                    }
                } else {
                    // 类型匹配，直接使用set_clause.rhs.raw->data修改记录
                    memcpy(record->data + col->offset, set_clause.rhs.raw->data, col->len);
                }
            }
              // 先检查索引的唯一性约束
            for (size_t i = 0; i < tab_.indexes.size(); ++i) {
                auto& index = tab_.indexes[i];
                auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols)).get();
                
                // 构建索引键值
                char* key = new char[index.col_tot_len];
                int offset = 0;
                for (size_t j = 0; j < index.col_num; ++j) {
                    memcpy(key + offset, record->data + index.cols[j].offset, index.cols[j].len);
                    offset += index.cols[j].len;
                }
                
                // 检查唯一性约束
                std::vector<Rid> result;
                bool key_exists = ih->get_value(key, &result, context_->txn_);
                
                if (key_exists) {
                    // 如果找到了记录，检查是否是当前记录自己
                    bool is_self = false;
                    for (const auto& found_rid : result) {
                        if (found_rid == rid) {
                            is_self = true;
                            break;
                        }
                    }
                    
                    // 如果不是自己，说明键值已存在，违反唯一性约束
                    if (!is_self) {
                        delete[] key;
                        std::string index_name = sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols);
                        throw NonUniqueIndexError(tab_name_, {index_name});
                    }
                }
                delete[] key;
            }
            
            // 处理索引更新 - 同时处理删除旧索引和插入新索引
            for (size_t i = 0; i < tab_.indexes.size(); ++i) {
                auto& index = tab_.indexes[i];
                auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols)).get();
                
                // 准备旧键和新键
                char* old_key = new char[index.col_tot_len];
                char* new_key = new char[index.col_tot_len];
                
                int offset = 0;
                for (size_t j = 0; j < index.col_num; ++j) {
                    memcpy(old_key + offset, old_record->data + index.cols[j].offset, index.cols[j].len);
                    memcpy(new_key + offset, record->data + index.cols[j].offset, index.cols[j].len);
                    offset += index.cols[j].len;
                }
                
                // 删除旧索引并插入新索引
                ih->delete_entry(old_key, context_->txn_);
                ih->insert_entry(new_key, rid, context_->txn_);
                
                delete[] old_key;
                delete[] new_key;
            }
            
            // 使用update_record函数更新记录
            fh_->update_record(rid, record->data, context_);
        }
        
        // 返回nullptr表示操作完成
        return nullptr;
    }

    Rid &rid() override { return _abstract_rid; }
};