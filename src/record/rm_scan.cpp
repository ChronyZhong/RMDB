/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "rm_scan.h"
#include "rm_file_handle.h"

/**
 * @brief 初始化file_handle和rid
 * @param file_handle
 */
RmScan::RmScan(const RmFileHandle *file_handle) : file_handle_(file_handle) {
    // Todo:
    // 初始化file_handle和rid（指向第一个存放了记录的位置）
    rid_.page_no = 1;  // 从第1页开始扫描，第0页是文件头页
    rid_.slot_no = -1; // 初始化为-1，在第一次调用next()时会移到第一个slot
    
    // 寻找第一个有效记录
    next();
}

/**
 * @brief 找到文件中下一个存放了记录的位置
 */
void RmScan::next() {
    // Todo:
    // 找到文件中下一个存放了记录的非空闲位置，用rid_来指向这个位置
    if (rid_.page_no >= file_handle_->file_hdr_.num_pages) {
        // 已经到达文件末尾，没有更多记录
        return;
    }
    
    // 获取当前文件头信息
    RmFileHdr file_hdr = file_handle_->file_hdr_;
    
    while (rid_.page_no < file_hdr.num_pages) {
        // 获取当前页面的句柄
        RmPageHandle page_handle = file_handle_->fetch_page_handle(rid_.page_no);
        
        // 在当前页内寻找下一个非空slot
        rid_.slot_no++;
        
        // 在当前页内继续查找有效记录
        while (rid_.slot_no < file_hdr.num_records_per_page) {
            if (Bitmap::is_set(page_handle.bitmap, rid_.slot_no)) {
                // 找到有效记录，返回
                return;
            }
            rid_.slot_no++;
        }
        
        // 当前页没有更多记录，移到下一页
        rid_.page_no++;
        rid_.slot_no = -1;  // 重置slot_no，下次循环会加1变为0
    }
}

/**
 * @brief ​ 判断是否到达文件末尾
 */
bool RmScan::is_end() const {
    // Todo: 修改返回值
    return rid_.page_no >= file_handle_->file_hdr_.num_pages;
}

/**
 * @brief RmScan内部存放的rid
 */
Rid RmScan::rid() const {
    return rid_;
}