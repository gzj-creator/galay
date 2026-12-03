#ifndef GALAY_TEST_MONGO_ASYNC_RESULT_HELPER_H
#define GALAY_TEST_MONGO_ASYNC_RESULT_HELPER_H

#include <expected>
#include <string>
#include <utility>

#include <galay/cpp/galay-kernel/core/task.h>

#include <galay/cpp/galay-mongo/base/mongo_error.h>

namespace mongo_test
{

template <typename T>
std::expected<T, galay::mongo::MongoError>
unwrap_mongo_task_result(std::expected<std::expected<T, galay::mongo::MongoError>,
                                    galay::kernel::detail::TaskResultError>&& task_result,
                      galay::mongo::MongoErrorType fallback = galay::mongo::MongoErrorType::kInternal)
{
    if (!task_result) {
        return std::unexpected(galay::mongo::MongoError(
            fallback,
            std::string(task_result.error().message())));
    }
    return std::move(task_result.value());
}

} // namespace mongo_test

#endif // GALAY_TEST_MONGO_ASYNC_RESULT_HELPER_H
