/**
 * @file trie.hpp
 * @brief 字典树（Trie）实现
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 提供字典树的插入、查找、前缀匹配、删除和词频统计功能。
 */

#ifndef GALAY_UTILS_TRIE_TREE_HPP
#define GALAY_UTILS_TRIE_TREE_HPP

#include "../common/defn.hpp"
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <utility>

namespace galay::utils {

/**
 * @brief 字典树节点
 * @details 存储子节点映射、单词结束标记和词频计数。
 */
class TrieNode {
public:
    TrieNode() : m_isEnd(false), m_count(0) {}

    std::unordered_map<char, std::unique_ptr<TrieNode>> children; ///< 子节点映射
    bool m_isEnd; ///< 是否为单词结束节点
    int m_count; ///< 经过此节点的单词计数
};

/**
 * @brief 字典树（Trie）
 * @details 支持单词插入、查找、前缀匹配、删除和词频统计。
 */
class TrieTree {
public:
    TrieTree() = default;

    TrieTree(TrieTree&& other) noexcept
        : m_root(std::move(other.m_root)), m_size(std::exchange(other.m_size, 0)) {}

    TrieTree& operator=(TrieTree&& other) noexcept {
        if (this != &other) {
            m_root = std::move(other.m_root);
            m_size = std::exchange(other.m_size, 0);
        }
        return *this;
    }

    /**
     * @brief 显式深拷贝整棵字典树
     * @return 拥有独立节点的字典树副本
     */
    [[nodiscard]] TrieTree clone() const {
        TrieTree copy;
        copy.m_root = clone_node(m_root.get());
        copy.m_size = m_size;
        return copy;
    }

    /**
     * @brief 添加单词到字典树
     * @param word 待添加的单词
     * @return 无返回值
     */
    void add(const std::string& word) {
        if (word.empty()) return;
        if (!m_root) m_root = std::make_unique<TrieNode>();

        TrieNode* node = m_root.get();
        for (char c : word) {
            if (node->children.find(c) == node->children.end()) {
                node->children[c] = std::make_unique<TrieNode>();
            }
            node = node->children[c].get();
        }

        if (!node->m_isEnd) {
            node->m_isEnd = true;
            ++m_size;
        }
        ++node->m_count;
    }

    /**
     * @brief 检查字典树是否包含指定单词
     * @param word 目标单词
     * @return 存在返回 true
     */
    bool contains(const std::string& word) const {
        TrieNode* node = find_node(word);
        return node != nullptr && node->m_isEnd;
    }

    /**
     * @brief 检查是否存在以指定前缀开头的单词
     * @param prefix 前缀字符串
     * @return 存在返回 true
     */
    bool starts_with(const std::string& prefix) const {
        return prefix.empty() || find_node(prefix) != nullptr;
    }

    /**
     * @brief 查询单词的出现次数
     * @param word 目标单词
     * @return 出现次数，不存在返回 0
     */
    int query(const std::string& word) const {
        TrieNode* node = find_node(word);
        if (node && node->m_isEnd) {
            return node->m_count;
        }
        return 0;
    }

    /**
     * @brief 从字典树中移除单词
     * @param word 目标单词
     * @return 移除成功返回 true
     */
    bool remove(const std::string& word) {
        if (word.empty() || !contains(word)) {
            return false;
        }

        remove_helper(m_root.get(), word, 0);
        --m_size;
        return true;
    }

    /**
     * @brief 获取以指定前缀开头的所有单词
     * @param prefix 前缀字符串
     * @return 匹配的单词列表
     */
    std::vector<std::string> get_words_with_prefix(const std::string& prefix) const {
        std::vector<std::string> result;
        TrieNode* node = find_node(prefix);

        if (node) {
            collect_words(node, prefix, result);
        }

        return result;
    }

    /**
     * @brief 获取字典树中的所有单词
     * @return 所有单词列表
     */
    std::vector<std::string> get_all_words() const {
        return get_words_with_prefix("");
    }

    /**
     * @brief 获取单词数量
     * @return 对应的大小或数量
     */
    size_t size() const { return m_size; }
    /**
     * @brief 判断字典树是否为空
     * @return 为空时返回 true，否则返回 false
     */
    bool empty() const { return m_size == 0; }

    void clear() {
        m_root.reset();
        m_size = 0;
    }

private:
    TrieTree(const TrieTree&) = delete;
    TrieTree& operator=(const TrieTree&) = delete;

    static std::unique_ptr<TrieNode> clone_node(const TrieNode* node) {
        if (node == nullptr) {
            return nullptr;
        }

        auto copy = std::make_unique<TrieNode>();
        copy->m_isEnd = node->m_isEnd;
        copy->m_count = node->m_count;
        for (const auto& [character, child] : node->children) {
            copy->children.emplace(character, clone_node(child.get()));
        }
        return copy;
    }

    TrieNode* find_node(const std::string& prefix) const {
        TrieNode* node = m_root.get();
        if (!node) return nullptr;
        for (char c : prefix) {
            auto it = node->children.find(c);
            if (it == node->children.end()) {
                return nullptr;
            }
            node = it->second.get();
        }
        return node;
    }

    void collect_words(TrieNode* node, const std::string& prefix, std::vector<std::string>& result) const {
        if (node->m_isEnd) {
            result.push_back(prefix);
        }

        for (const auto& [c, child] : node->children) {
            collect_words(child.get(), prefix + c, result);
        }
    }

    bool remove_helper(TrieNode* node, const std::string& word, size_t depth) {
        if (depth == word.length()) {
            if (node->m_isEnd) {
                node->m_isEnd = false;
                node->m_count = 0;
                return node->children.empty();
            }
            return false;
        }

        char c = word[depth];
        auto it = node->children.find(c);
        if (it == node->children.end()) {
            return false;
        }

        bool shouldDelete = remove_helper(it->second.get(), word, depth + 1);

        if (shouldDelete) {
            node->children.erase(it);
            return !node->m_isEnd && node->children.empty();
        }

        return false;
    }

    std::unique_ptr<TrieNode> m_root;
    size_t m_size = 0;
};

} // namespace galay::utils

#endif // GALAY_UTILS_TRIE_TREE_HPP
