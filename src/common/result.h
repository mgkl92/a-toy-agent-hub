#ifndef AGENT_HUB_SRC_COMMON_RESULT_H_
#define AGENT_HUB_SRC_COMMON_RESULT_H_

#include <string>
#include <utility>

namespace agent_hub::common {

// Minimal StatusOr-style result used because the project builds without
// exceptions. `T` must be default constructible.
template <typename T>
class Result {
 public:
  Result() = default;

  static Result Success(T value) {
    Result result;
    result.ok_ = true;
    result.value_ = std::move(value);
    return result;
  }

  static Result Failure(std::string error) {
    Result result;
    result.ok_ = false;
    result.error_ = std::move(error);
    return result;
  }

  // Stable machine-readable failure code with a human-readable message.
  static Result Failure(std::string code, std::string error) {
    Result result;
    result.ok_ = false;
    result.error_code_ = std::move(code);
    result.error_ = std::move(error);
    return result;
  }

  bool ok() const { return ok_; }
  const T& value() const { return value_; }
  T& value() { return value_; }
  T&& TakeValue() && { return std::move(value_); }
  const std::string& error() const { return error_; }
  const std::string& error_code() const { return error_code_; }

 private:
  bool ok_ = false;
  T value_{};
  std::string error_;
  std::string error_code_;
};

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_RESULT_H_
