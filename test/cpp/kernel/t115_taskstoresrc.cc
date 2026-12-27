/**
 * @file t115_taskstoresrc.cc
 * @brief 用途：锁定 Task 完成态内嵌与 TaskState 池化分配的源码边界。
 * 关键覆盖点：协程 Task/JoinHandle 不再持有独立 shared_ptr 完成态、TaskPromise 不再 make_shared、
 * TaskState 提供 class-specific operator new/delete 入口。
 * 通过条件：源码包含目标 token，且移除了旧的 shared_ptr 热路径。
 */

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

std::filesystem::path project_root() {
    return std::filesystem::path(GALAY_SOURCE_ROOT);
}

std::string read_all(const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input.is_open()) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

bool contains_text(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

}  // namespace

int main() {
    const auto root = project_root();
    const auto task_h = root / "galay-kernel" / "core" / "task.h";
    const auto task_ref_h = root / "galay-kernel" / "core" / "task_ref.h";
    const auto task_cc = root / "galay-kernel" / "core" / "task.cc";

    const std::string task_h_text = read_all(task_h);
    const std::string task_ref_h_text = read_all(task_ref_h);
    const std::string task_cc_text = read_all(task_cc);
    if (task_h_text.empty() || task_ref_h_text.empty() || task_cc_text.empty()) {
        std::cerr << "[T115] failed to read Task sources\n";
        return 1;
    }

    if (contains_text(task_h_text, "Task(TaskRef task, std::shared_ptr<TaskCompletionState<T>> completion)")) {
        std::cerr << "[T115] expected Task<T> coroutine path to stop storing shared_ptr completion state\n";
        return 1;
    }
    if (contains_text(task_h_text, "Task(TaskRef task, std::shared_ptr<TaskCompletionState<void>> completion)")) {
        std::cerr << "[T115] expected Task<void> coroutine path to stop storing shared_ptr completion state\n";
        return 1;
    }
    if (contains_text(task_h_text, "std::shared_ptr<TaskCompletionState<T>> m_completion")) {
        std::cerr << "[T115] expected Task<T> storage to stop embedding shared_ptr completion state\n";
        return 1;
    }
    if (contains_text(task_h_text, "std::shared_ptr<TaskCompletionState<void>> m_completion")) {
        std::cerr << "[T115] expected Task<void> storage to stop embedding shared_ptr completion state\n";
        return 1;
    }
    if (contains_text(task_h_text, "std::make_shared<TaskCompletionState<T>>()")) {
        std::cerr << "[T115] expected TaskPromise<T> to stop allocating shared_ptr completion state\n";
        return 1;
    }
    if (contains_text(task_h_text, "std::make_shared<TaskCompletionState<void>>()")) {
        std::cerr << "[T115] expected TaskPromise<void> to stop allocating shared_ptr completion state\n";
        return 1;
    }
    if (!contains_text(task_ref_h_text, "static void* operator new(std::size_t size);")) {
        std::cerr << "[T115] expected TaskState in task_ref.h to declare class-specific operator new\n";
        return 1;
    }
    if (!contains_text(task_ref_h_text, "static void operator delete(void* ptr, std::size_t size) noexcept;")) {
        std::cerr << "[T115] expected TaskState in task_ref.h to declare sized operator delete\n";
        return 1;
    }
    if (contains_text(task_h_text, "struct TaskWaiter") ||
        contains_text(task_ref_h_text, "struct TaskWaiter") ||
        contains_text(task_cc_text, "new TaskWaiter")) {
        std::cerr << "[T115] expected TaskState wait to avoid a separately allocated waiter\n";
        return 1;
    }
    if (!contains_text(task_cc_text, "thread_local TaskStateFreeNode* g_taskStateFreeList = nullptr;")) {
        std::cerr << "[T115] expected task.cc to keep a thread-local TaskState freelist\n";
        return 1;
    }
    if (!contains_text(task_h_text, "struct TaskCompletionStateBase") ||
        !contains_text(task_h_text, "struct TaskCompletionState : detail::TaskCompletionStateBase") ||
        !contains_text(task_h_text, "struct TaskCompletionState<void> : detail::TaskCompletionStateBase")) {
        std::cerr << "[T115] expected TaskCompletionState<T> and TaskCompletionState<void> to share TaskCompletionStateBase\n";
        return 1;
    }

    std::cout << "T115-RuntimeTaskStorageSourceCase PASS\n";
    return 0;
}
