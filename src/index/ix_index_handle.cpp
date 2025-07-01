/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "ix_index_handle.h"

#include "ix_scan.h"
#include "storage/page_guard.h"
#include <unordered_set>

/**
 * @brief 在当前node中查找第一个>=target的key_idx
 *
 * @return key_idx，范围为[0,num_key)，如果返回的key_idx=num_key，则表示target大于最后一个key
 * @note 返回key index（同时也是rid index），作为slot no
 */
int IxNodeHandle::lower_bound(const char *target) const
{
    int l = 0, r = page_hdr->num_key;
    while (l < r)
    {
        int mid = (l + r) >> 1;
        int cmp = ix_compare(get_key(mid), target, file_hdr->col_types_, file_hdr->col_lens_);
        if (cmp < 0)
        {
            l = mid + 1;
        }
        else
        {
            r = mid;
        }
    }
    return l;
}

/**
 * @brief 在当前node中查找第一个>target的key_idx
 *
 * @return key_idx，范围为[1,num_key)，如果返回的key_idx=num_key，则表示target大于等于最后一个key
 * @note 注意此处的范围从1开始
 */
int IxNodeHandle::upper_bound(const char *target) const
{
    int l = 1, r = page_hdr->num_key;
    while (l < r)
    {
        int mid = (l + r) >> 1;
        int cmp = ix_compare(get_key(mid), target, file_hdr->col_types_, file_hdr->col_lens_);
        if (cmp <= 0)
        {
            l = mid + 1;
        }
        else
        {
            r = mid;
        }
    }
    return l;
}

/**
 * @brief 用于叶子结点根据key来查找该结点中的键值对
 * 值value作为传出参数，函数返回是否查找成功
 *
 * @param key 目标key
 * @param[out] value 传出参数，目标key对应的Rid
 * @return 目标key是否存在
 */
bool IxNodeHandle::leaf_lookup(const char *key, Rid **value)
{
    int pos = lower_bound(key);
    if (pos == page_hdr->num_key || ix_compare(get_key(pos), key, file_hdr->col_types_, file_hdr->col_lens_) != 0)
    {
        return false;
    }
    *value = get_rid(pos);
    return true;
}

/**
 * 用于内部结点（非叶子节点）查找目标key所在的孩子结点（子树）
 * @param key 目标key
 * @return page_id_t 目标key所在的孩子节点（子树）的存储页面编号
 */
page_id_t IxNodeHandle::internal_lookup(const char *key) 
{
    return value_at(upper_bound(key) - 1);
}

/**
 * @brief 在指定位置插入n个连续的键值对
 * 将key的前n位插入到原来keys中的pos位置；将rid的前n位插入到原来rids中的pos位置
 *
 * @param pos 要插入键值对的位置
 * @param (key, rid) 连续键值对的起始地址，也就是第一个键值对，可以通过(key, rid)来获取n个键值对
 * @param n 键值对数量
 * @note [0,pos)           [pos,num_key)
 *                            key_slot
 *                            /      \
 *                           /        \
 *       [0,pos)     [pos,pos+n)   [pos+n,num_key+n)
 *                      key           key_slot
 */
void IxNodeHandle::insert_pairs(int pos, const char *key, const Rid *rid, int n)
{
    if (pos < 0 || pos > page_hdr->num_key)
    {
        throw IndexEntryNotFoundError();
    }
    char *cur_key = get_key(pos);
    Rid *cur_rid = get_rid(pos);
    int num_keys = page_hdr->num_key;
    int cols_len = file_hdr->col_tot_len_;
    if (pos < num_keys)
    {
        memmove(cur_key + n * cols_len, cur_key, (num_keys - pos) * cols_len);
        memmove(cur_rid + n, cur_rid, (num_keys - pos) * sizeof(Rid));
    }
    memcpy(cur_key, key, n * cols_len);
    memcpy(cur_rid, rid, n * sizeof(Rid));
    page_hdr->num_key += n;
}

/**
 * @brief 用于在结点中插入单个键值对。
 * 函数返回插入后的键值对数量和插入位置
 *
 * @param (key, value) 要插入的键值对
 * @return std::pair<int, int> {插入后键值对数量, 插入位置或-1(未插入)}
 */
std::pair<int, int> IxNodeHandle::insert(const char *key, const Rid &value)
{
    int pos = lower_bound(key);
    if (pos < page_hdr->num_key && ix_compare(get_key(pos), key, file_hdr->col_types_, file_hdr->col_lens_) == 0)
    {
        // key重复，不插入
        return {page_hdr->num_key, -1};
    }
    insert_pair(pos, key, value);
    return {page_hdr->num_key, pos};
}

/**
 * @brief 用于在结点中的指定位置删除单个键值对
 *
 * @param pos 要删除键值对的位置
 */
void IxNodeHandle::erase_pair(int pos)
{
    if (pos < 0 || pos >= page_hdr->num_key)
    {
        throw IndexEntryNotFoundError();
    }
    char *cur_key = get_key(pos);
    Rid *cur_rid = get_rid(pos);
    int num_keys = page_hdr->num_key;
    int cols_len = file_hdr->col_tot_len_;
    memmove(cur_key, cur_key + cols_len, (num_keys - pos - 1) * cols_len);
    memmove(cur_rid, cur_rid + 1, (num_keys - pos - 1) * sizeof(Rid));
    --page_hdr->num_key;
}

/**
 * @brief 用于在结点中删除指定key的键值对。函数返回删除后的键值对数量和删除位置
 *
 * @param key 要删除的键值对key值
 * @return std::pair<int, int> {删除后键值对数量, 删除位置或-1(未删除)}
 */
std::pair<int, int> IxNodeHandle::remove(const char *key)
{
    int pos = lower_bound(key);
    if (pos < page_hdr->num_key && ix_compare(get_key(pos), key, file_hdr->col_types_, file_hdr->col_lens_) == 0)
    {
        erase_pair(pos);
        return {page_hdr->num_key, pos};
    }
    return {page_hdr->num_key, -1};
}

IxIndexHandle::IxIndexHandle(DiskManager *disk_manager, BufferPoolManager *buffer_pool_manager, int fd)
    : disk_manager_(disk_manager), buffer_pool_manager_(buffer_pool_manager), fd_(fd)
{
    // init file_hdr_
    disk_manager_->read_page(fd, IX_FILE_HDR_PAGE, (char *)&file_hdr_, sizeof(file_hdr_));
    char *buf = new char[PAGE_SIZE];
    memset(buf, 0, PAGE_SIZE);
    disk_manager_->read_page(fd, IX_FILE_HDR_PAGE, buf, PAGE_SIZE);
    file_hdr_ = new IxFileHdr();
    file_hdr_->deserialize(buf);

    // disk_manager管理的fd对应的文件中，设置从file_hdr_->num_pages开始分配page_no
    int now_page_no = disk_manager_->get_fd2pageno(fd);
    disk_manager_->set_fd2pageno(fd, now_page_no + 1);
}


// 释放所有在事务中加锁的页面
void IxIndexHandle::release_all_index_latch_page(Transaction *transaction)
{
    if (transaction != nullptr)
    {
        for (auto &page : *transaction->get_index_latch_page_set())
        {
            page->WUnlatch();
            buffer_pool_manager_->unpin_page(page->get_page_id(), false);
        }
        transaction->get_index_latch_page_set()->clear();
    }
}

// get_rid 适配 shared_ptr
Rid IxIndexHandle::get_rid(const Iid &iid) const
{
    auto node = fetch_node(iid.page_no);
    if (iid.slot_no >= node->get_size())
    {
        throw IndexEntryNotFoundError();
    }
    buffer_pool_manager_->unpin_page(node->get_page_id(), false);
    return *node->get_rid(iid.slot_no);
}

// 修正 get_key 构造参数顺序
RmRecord IxIndexHandle::get_key(const Iid &iid) const
{
    auto node = fetch_node(iid.page_no);
    if (iid.slot_no >= node->get_size())
    {
        buffer_pool_manager_->unpin_page(node->get_page_id(), false);
        throw IndexEntryNotFoundError();
    }
    RmRecord record(file_hdr_->col_tot_len_, node->get_key(iid.slot_no));
    buffer_pool_manager_->unpin_page(node->get_page_id(), false);
    return record;
}

// leaf_end/leaf_begin 适配 shared_ptr
Iid IxIndexHandle::leaf_end() const
{
    auto node = fetch_node(file_hdr_->last_leaf_);
    Iid iid = {.page_no = file_hdr_->last_leaf_, .slot_no = node->get_size()};
    buffer_pool_manager_->unpin_page(node->get_page_id(), false);
    return iid;
}

Iid IxIndexHandle::leaf_begin() const
{
    Iid iid = {.page_no = file_hdr_->first_leaf_, .slot_no = 0};
    return iid;
}

std::shared_ptr<IxNodeHandle> IxIndexHandle::fetch_node(int page_no) const
{
    Page *page = buffer_pool_manager_->fetch_page(PageId{fd_, page_no});
    return std::make_shared<IxNodeHandle>(file_hdr_, page);
}
std::shared_ptr<IxNodeHandle> IxIndexHandle::create_node()
{
    ++file_hdr_->num_pages_;
    PageId new_page_id = {.fd = fd_, .page_no = INVALID_PAGE_ID};
    auto *page = buffer_pool_manager_->new_page(&new_page_id);
    return std::make_shared<IxNodeHandle>(file_hdr_, page);
}

// maintain_child/maintain_parent/erase_leaf 适配 shared_ptr
void IxIndexHandle::maintain_child(std::shared_ptr<IxNodeHandle> &node, int child_idx)
{
    if (!node->is_leaf_page())
    {
        int child_page_no = node->value_at(child_idx);
        auto child = fetch_node(child_page_no);
        child->set_parent_page_no(node->get_page_no());
        buffer_pool_manager_->unpin_page(child->get_page_id(), true);
    }
}

void IxIndexHandle::maintain_parent(std::shared_ptr<IxNodeHandle> &node)
{
    auto curr = node;
    while (curr->get_parent_page_no() != IX_NO_PAGE)
    {
        auto parent = fetch_node(curr->get_parent_page_no());
        int rank = parent->find_child(curr);
        char *parent_key = parent->get_key(rank);
        char *child_first_key = curr->get_key(0);
        if (memcmp(parent_key, child_first_key, file_hdr_->col_tot_len_) == 0)
        {
            assert(buffer_pool_manager_->unpin_page(parent->get_page_id(), true));
            break;
        }
        memcpy(parent_key, child_first_key, file_hdr_->col_tot_len_);
        curr = parent;
        assert(buffer_pool_manager_->unpin_page(parent->get_page_id(), true));
    }
}

void IxIndexHandle::erase_leaf(std::shared_ptr<IxNodeHandle> &leaf)
{
    assert(leaf->is_leaf_page());
    auto prev = fetch_node(leaf->get_prev_leaf());
    prev->set_next_leaf(leaf->get_next_leaf());
    buffer_pool_manager_->unpin_page(prev->get_page_id(), true);
    auto next = fetch_node(leaf->get_next_leaf());
    next->set_prev_leaf(leaf->get_prev_leaf());
    buffer_pool_manager_->unpin_page(next->get_page_id(), true);
}

// 删除node时，更新file_hdr_.num_pages
void IxIndexHandle::release_node_handle(IxNodeHandle &node)
{
    --file_hdr_->num_pages_;
}

/**
 * @brief 用于查找指定键所在的叶子结点
 * @param key 要查找的目标key值
 * @param operation 查找到目标键值对后要进行的操作类型
 * @param transaction 事务参数，如果不需要则默认传入nullptr
 * @return [leaf node] and [root_is_latched] 返回目标叶子结点以及根结点是否加锁
 * @note need to Unlatch and unpin the leaf node outside!
 * 注意：用了FindLeafPage之后一定要unlatch叶结点，否则下次latch该结点会堵塞！
 */
std::pair<std::shared_ptr<IxNodeHandle>, bool> IxIndexHandle::find_leaf_page(const char *key, Operation operation,
                                                                             Transaction *transaction, bool find_first)
{
    static thread_local std::unordered_set<void *> held_write_locks;
    root_latch_.lock();
    bool is_root_locked = true;
    auto node = fetch_node(file_hdr_->root_page_);
    if (operation == Operation::FIND)
    {
        node->page->RLatch();
        root_latch_.unlock();
        is_root_locked = false;
    }
    else
    {
        node->page->WLatch();
        if (node->isSafe(operation))
        {
            root_latch_.unlock();
            is_root_locked = false;
        }
    }
    while (!node->is_leaf_page())
    {
        auto child_node = fetch_node(find_first ? node->value_at(0) : node->internal_lookup(key));
        if (operation == Operation::FIND)
        {
            child_node->page->RLatch();
            node->page->RUnlatch();
            buffer_pool_manager_->unpin_page(node->get_page_id(), false);
        }
        else
        {
            child_node->page->WLatch();
            if (transaction)
                transaction->append_index_latch_page_set(node->page);
            if (child_node->isSafe(operation))
            {
                if (is_root_locked)
                {
                    root_latch_.unlock();
                    is_root_locked = false;
                }
                release_all_index_latch_page(transaction);
            }
        }
        node = child_node;
    }
    return {node, is_root_locked};
}

/**
 * @brief 用于查找指定键在叶子结点中的对应的值result
 *
 * @param key 查找的目标key值
 * @param result 用于存放结果的容器
 * @param transaction 事务指针
 * @return bool 返回目标键值对是否存在
 */
bool IxIndexHandle::get_value(const char *key, std::vector<Rid> *result, Transaction *transaction)
{
    auto leaf_node = find_leaf_page(key, Operation::FIND, transaction, false).first;
    Rid *rid;
    if (leaf_node->leaf_lookup(key, &rid))
    {
        leaf_node->page->RUnlatch();
        buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), false);
        result->emplace_back(*rid);
        return true;
    }
    leaf_node->page->RUnlatch();
    buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), false);
    return false;
}

/**
 * @brief  将传入的一个node拆分(Split)成两个结点，在node的右边生成一个新结点new node
 * @param node 需要拆分的结点
 * @return 拆分得到的new_node
 * @note need to unpin the new node outside
 * 注意：本函数执行完毕后，原node和new node都需要在函数外面进行unpin
 */
std::shared_ptr<IxNodeHandle> IxIndexHandle::split(std::shared_ptr<IxNodeHandle> &node)
{
    auto new_sibling_node = create_node();
    new_sibling_node->page->WLatch();
    int split_point = node->get_min_size();
    if (node->is_leaf_page())
    {
        new_sibling_node->set_prev_leaf(node->get_page_no());
        new_sibling_node->set_next_leaf(node->get_next_leaf());
        node->set_next_leaf(new_sibling_node->get_page_no());
        auto next_leaf = fetch_node(new_sibling_node->get_next_leaf());
        next_leaf->page->WLatch();
        next_leaf->set_prev_leaf(new_sibling_node->get_page_no());
        next_leaf->page->WUnlatch();
        buffer_pool_manager_->unpin_page(next_leaf->get_page_id(), true);
    }
    new_sibling_node->page_hdr->num_key = 0;
    new_sibling_node->page_hdr->is_leaf = node->is_leaf_page();
    new_sibling_node->page_hdr->parent = node->get_parent_page_no();
    new_sibling_node->insert_pairs(0, node->get_key(split_point), node->get_rid(split_point), node->page_hdr->num_key - split_point);
    node->set_size(split_point);
    if (new_sibling_node->is_internal_page())
    {
        for (int i = 0; i < new_sibling_node->page_hdr->num_key; ++i)
        {
            maintain_child(new_sibling_node, i);
        }
    }
    return new_sibling_node;
}

/**
 * @brief Insert key & value pair into internal page after split
 * 拆分(Split)后，向上找到old_node的父结点
 * 将new_node的第一个key插入到父结点，其位置在 父结点指向old_node的孩子指针 之后
 * 如果插入后>=maxsize，则必须继续拆分父结点，然后在其父结点的父结点再插入，即需要递归
 * 直到找到的old_node为根结点时，结束递归（此时将会新建一个根R，关键字为key，old_node和new_node为其孩子）
 *
 * @param (old_node, new_node) 原结点为old_node，old_node被分裂之后产生了新的右兄弟结点new_node
 * @param key 要插入parent的key
 * @note 一个结点插入了键值对之后需要分裂，分裂后左半部分的键值对保留在原结点，在参数中称为old_node，
 * 右半部分的键值对分裂为新的右兄弟节点，在参数中称为new_node（参考Split函数来理解old_node和new_node）
 * @note 本函数执行完毕后，new node和old node都需要在函数外面进行unpin
 */
void IxIndexHandle::insert_into_parent(std::shared_ptr<IxNodeHandle> &old_node, const char *key, std::shared_ptr<IxNodeHandle> &new_node, Transaction *transaction)
{
    if (old_node->is_root_page())
    {
        auto new_root = create_node();
        new_root->page_hdr->parent = IX_NO_PAGE;
        new_root->page_hdr->num_key = 0;
        new_root->page_hdr->is_leaf = false;
        new_root->page_hdr->prev_leaf = new_root->page_hdr->next_leaf = IX_NO_PAGE;
        new_root->insert_pair(0, old_node->get_key(0), {old_node->get_page_no(), -1});
        new_root->insert_pair(1, key, {new_node->get_page_no(), -1});
        old_node->set_parent_page_no(new_root->get_page_no());
        new_node->set_parent_page_no(new_root->get_page_no());
        file_hdr_->root_page_ = new_root->get_page_no();
        root_latch_.unlock();
        buffer_pool_manager_->unpin_page(new_root->get_page_id(), true);
        release_all_index_latch_page(transaction);
    }
    else
    {
        auto parent_node = fetch_node(old_node->get_parent_page_no());
        parent_node->insert_pair(parent_node->find_child(old_node) + 1, key, {new_node->get_page_no(), -1});
        if (parent_node->isFull())
        {
            auto new_sibling_node = split(parent_node);
            insert_into_parent(parent_node, new_sibling_node->get_key(0), new_sibling_node, transaction);
            new_sibling_node->page->WUnlatch();
            buffer_pool_manager_->unpin_page(new_sibling_node->get_page_id(), true);
        }
        release_all_index_latch_page(transaction);
        buffer_pool_manager_->unpin_page(parent_node->get_page_id(), true);
    }
}

/**
 * @brief 合并(Coalesce)函数是将node和其直接前驱进行合并，也就是和它左边的neighbor_node进行合并；
 * 假设node一定在右边。如果上层传入的index=0，说明node在左边，那么交换node和neighbor_node，保证node在右边；合并到左结点，实际上就是删除了右结点；
 * Move all the key & value pairs from one page to its sibling page, and notify buffer pool manager to delete this page.
 * Parent page must be adjusted to take info of deletion into account. Remember to deal with coalesce or redistribute
 * recursively if necessary.
 *
 * @param neighbor_node sibling page of input "node" (neighbor_node是node的前结点)
 * @param node input from method coalesceOrRedistribute() (node结点是需要被删除的)
 * @param parent parent page of input "node"
 * @param index node在parent中的rid_idx
 * @return true means parent node should be deleted, false means no deletion happend
 * @note Assume that *neighbor_node is the left sibling of *node (neighbor -> node)
 */
bool IxIndexHandle::coalesce(std::shared_ptr<IxNodeHandle> *neighbor_node, std::shared_ptr<IxNodeHandle> *node, std::shared_ptr<IxNodeHandle> *parent, int index, Transaction *transaction, bool *root_is_latched)
{
    if (index == 0)
    {
        std::swap(neighbor_node, node);
        ++index;
    }
    auto &node_ = *node;
    auto &neighbor_node_ = *neighbor_node;
    int prev_size = neighbor_node_->get_size();
    neighbor_node_->insert_pairs(prev_size, node_->keys, node_->rids, node_->get_size());
    if (node_->is_internal_page())
    {
        for (int pos = prev_size; pos < neighbor_node_->get_size(); ++pos)
        {
            maintain_child(neighbor_node_, pos);
        }
    }
    else
    {
        erase_leaf(node_);
        if (node_->get_page_no() == file_hdr_->last_leaf_)
        {
            file_hdr_->last_leaf_ = neighbor_node_->get_page_no();
        }
    }
    if (transaction)
        transaction->append_index_deleted_page(node_->page);
    release_node_handle(*node_);
    (*parent)->erase_pair(index);
    return coalesce_or_redistribute(*parent, transaction, root_is_latched);
}

/**
 * @brief 处理合并和重分配的逻辑
 *
 * @param node 执行完删除操作的结点
 * @param transaction 事务指针
 * @param root_is_latched 传出参数：根节点是否上锁，用于并发操作
 * @return 是否需要删除结点
 * @note User needs to first find the sibling of input page.
 * If sibling's size + input page's size >= 2 * page's minsize, then redistribute.
 * Otherwise, merge(Coalesce).
 */
bool IxIndexHandle::coalesce_or_redistribute(std::shared_ptr<IxNodeHandle> &node, Transaction *transaction, bool *root_is_latched)
{
    if (node->is_root_page())
    {
        bool is_delete = adjust_root(node);
        if (*root_is_latched)
        {
            root_latch_.unlock();
            *root_is_latched = false;
        }
        release_all_index_latch_page(transaction);
        return is_delete;
    }
    if (node->get_size() >= node->get_min_size())
    {
        release_all_index_latch_page(transaction);
        return false;
    }
    auto parent_node = fetch_node(node->get_parent_page_no());
    int index = parent_node->find_child(node);
    auto neighbor_node = fetch_node(parent_node->value_at(index == 0 ? 1 : index - 1));
    neighbor_node->page->WLatch();
    if (node->get_size() + neighbor_node->get_size() >= node->get_min_size() << 1)
    {
        if (*root_is_latched)
        {
            root_latch_.unlock();
            *root_is_latched = false;
        }
        redistribute(neighbor_node, node, parent_node, index);
        release_all_index_latch_page(transaction);
        buffer_pool_manager_->unpin_page(parent_node->get_page_id(), true);
        neighbor_node->page->WUnlatch();
        buffer_pool_manager_->unpin_page(neighbor_node->get_page_id(), true);
        return false;
    }
    if (coalesce(&neighbor_node, &node, &parent_node, index, transaction, root_is_latched))
    {
        if (transaction)
            transaction->append_index_deleted_page(parent_node->page);
    }
    buffer_pool_manager_->unpin_page(parent_node->get_page_id(), true);
    neighbor_node->page->WUnlatch();
    buffer_pool_manager_->unpin_page(neighbor_node->get_page_id(), true);
    return true;
}

/**
 * @brief 重新分配node和兄弟结点neighbor_node的键值对
 * Redistribute key & value pairs from one page to its sibling page. If index == 0, move sibling page's first key
 * & value pair into end of input "node", otherwise move sibling page's last key & value pair into head of input "node".
 *
 * @param neighbor_node sibling page of input "node"
 * @param node input from method coalesceOrRedistribute()
 * @param parent the parent of "node" and "neighbor_node"
 * @param index node在parent中的rid_idx
 * @note node是之前刚被删除过一个key的结点
 * index=0，则neighbor是node后继结点，表示：node(left)      neighbor(right)
 * index>0，则neighbor是node前驱结点，表示：neighbor(left)  node(right)
 * 注意更新parent结点的相关kv对
 */
void IxIndexHandle::redistribute(std::shared_ptr<IxNodeHandle> &neighbor_node, std::shared_ptr<IxNodeHandle> &node, std::shared_ptr<IxNodeHandle> &parent, int index)
{
    if (index == 0)
    {
        node->insert_pair(node->get_size(), neighbor_node->get_key(0), neighbor_node->get_rid(0));
        neighbor_node->erase_pair(0);
        parent->set_key(index + 1, neighbor_node->get_key(0));
        maintain_child(node, node->get_size() - 1);
    }
    else
    {
        node->insert_pair(0, neighbor_node->get_last_key(), neighbor_node->get_last_rid());
        neighbor_node->erase_pair(neighbor_node->get_size() - 1);
        parent->set_key(index, node->get_key(0));
        maintain_child(node, 0);
    }
}

/**
 * @brief 用于当根结点被删除了一个键值对之后的处理
 * @param old_root_node 原根节点
 * @return bool 根结点是否需要被删除
 * @note size of root page can be less than min size and this method is only called within coalesce_or_redistribute()
 */
bool IxIndexHandle::adjust_root(std::shared_ptr<IxNodeHandle> &old_root_node)
{
    if (old_root_node->is_leaf_page() && old_root_node->get_size() == 0)
    {
        file_hdr_->root_page_ = IX_INIT_ROOT_PAGE;
        return false;
    }
    if (old_root_node->is_internal_page() && old_root_node->get_size() == 1)
    {
        file_hdr_->root_page_ = old_root_node->remove_and_return_only_child();
        auto new_root_node = fetch_node(file_hdr_->root_page_);
        new_root_node->set_parent_page_no(IX_NO_PAGE);
        buffer_pool_manager_->unpin_page(new_root_node->get_page_id(), true);
        release_node_handle(*old_root_node);
        return true;
    }
    return false;
}

/**
 * @brief 将指定键值对插入到B+树中
 * @param (key, value) 要插入的键值对
 * @param transaction 事务指针
 * @return page_id_t 插入到的叶结点的page_no
 */
page_id_t IxIndexHandle::insert_entry(const char *key, const Rid &value, Transaction *transaction)
{
    // 唯一性约束检查：如果key已存在，抛出异常
    std::vector<Rid> exist_rids;
    if (get_value(key, &exist_rids, transaction)) {
        throw NonUniqueIndexError("", {}); // 可根据需要传入表名和列名
    }
    auto [leaf_node, is_root_locked] = find_leaf_page(key, Operation::INSERT, transaction, false);
    int old_size = leaf_node->get_size();
    const auto &[new_size, pos] = leaf_node->insert(key, value);
    if (new_size == old_size)
    {
        if (is_root_locked)
            root_latch_.unlock();
        release_all_index_latch_page(transaction);
        leaf_node->page->WUnlatch();
        buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), false);
        return IX_NO_PAGE;
    }
    if (pos == 0)
        maintain_parent(leaf_node);
    page_id_t return_page_id = INVALID_PAGE_ID;
    if (leaf_node->isFull())
    {
        auto new_sibling_node = split(leaf_node);
        if (leaf_node->get_page_no() == file_hdr_->last_leaf_)
        {
            file_hdr_->last_leaf_ = new_sibling_node->get_page_no();
        }
        insert_into_parent(leaf_node, new_sibling_node->get_key(0), new_sibling_node, transaction);
        leaf_node->page->WUnlatch();
        if (ix_compare(new_sibling_node->get_key(new_sibling_node->lower_bound(key)), key, file_hdr_->col_types_, file_hdr_->col_lens_) == 0)
        {
            return_page_id = new_sibling_node->get_page_no();
        }
        else
        {
            return_page_id = leaf_node->get_page_no();
        }
        new_sibling_node->page->WUnlatch();
        buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), true);
        buffer_pool_manager_->unpin_page(new_sibling_node->get_page_id(), true);
        return return_page_id;
    }
    leaf_node->page->WUnlatch();
    return_page_id = leaf_node->get_page_no();
    buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), true);
    return return_page_id;
}

/**
 * @brief 用于删除B+树中含有指定key的键值对
 * @param key 要删除的key值
 * @param transaction 事务指针
 */
bool IxIndexHandle::delete_entry(const char *key, Transaction *transaction)
{
    auto [leaf_node, is_root_locked] = find_leaf_page(key, Operation::DELETE, transaction, false);
    int old_size = leaf_node->get_size();
    const auto &[new_size, pos] = leaf_node->remove(key);
    if (new_size == old_size)
    {
        if (is_root_locked)
            root_latch_.unlock();
        release_all_index_latch_page(transaction);
        leaf_node->page->WUnlatch();
        buffer_pool_manager_->unpin_page(leaf_node->page->get_page_id(), false);
        return false;
    }
    if (pos == 0)
        maintain_parent(leaf_node);
    bool is_delete = coalesce_or_redistribute(leaf_node, transaction, &is_root_locked);
    if (is_root_locked)
        root_latch_.unlock();
    release_all_index_latch_page(transaction);
    leaf_node->page->WUnlatch();
    buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), true);
    if (is_delete && transaction)
    {
        transaction->get_index_deleted_page_set()->clear();
    }
    return true;
}

bool IxNodeHandle::isSafe(Operation operation) {
    int min_size = 2;
    if (!is_root_page()) {
        min_size = get_min_size();
    }
    if (operation == Operation::INSERT) {
        return get_size() + 1 < get_max_size();
    }
    if (operation == Operation::DELETE) {
        return get_size() > min_size;
    }
    return true;
}

Iid IxIndexHandle::lower_bound(const char *key) {
    auto leaf_node = find_leaf_page(key, Operation::FIND, nullptr, false).first;
    int pos = leaf_node->lower_bound(key);
    Iid iid{};
    if (pos == leaf_node->get_size()) {
        if (leaf_node->get_page_no() == file_hdr_->last_leaf_) {
            iid = {leaf_node->get_page_no(), pos};
        } else {
            iid = {leaf_node->get_next_leaf(), 0};
        }
    } else {
        iid = {leaf_node->get_page_no(), pos};
    }
    leaf_node->page->RUnlatch();
    buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), false);
    return iid;
}

Iid IxIndexHandle::upper_bound(const char *key) {
    auto leaf_node = find_leaf_page(key, Operation::FIND, nullptr, false).first;
    int pos = leaf_node->upper_bound(key);
    Iid iid{};
    if (pos == leaf_node->get_size()) {
        if (leaf_node->get_page_no() == file_hdr_->last_leaf_) {
            iid = {leaf_node->get_page_no(), pos};
        } else {
            iid = {leaf_node->get_next_leaf(), 0};
        }
    } else {
        if (pos == 1 && ix_compare(key, leaf_node->get_key(0), file_hdr_->col_types_, file_hdr_->col_lens_) < 0) {
            --pos;
        }
        iid = {leaf_node->get_page_no(), pos};
    }
    leaf_node->page->RUnlatch();
    buffer_pool_manager_->unpin_page(leaf_node->get_page_id(), false);
    return iid;
}

// 检查 key 是否唯一，如果唯一返回 true，否则返回 false，并将已存在的 rid 赋值给 value
bool IxIndexHandle::is_unique(const char *key, Rid &value, Transaction *transaction) {
    std::vector<Rid> result;
    if (get_value(key, &result, transaction)) {
        value = result[0];
        return false;
    }
    return true;
}