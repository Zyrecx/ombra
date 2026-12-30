#pragma once

#include <cstdlib>
#include <optional>
#include <string>

namespace ombra::test {

// Sets a variable (null: unsets it) and puts the old value back.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* v = std::getenv(name)) before_ = v;
        Put(value);
    }
    ~ScopedEnv() { Put(before_ ? before_->c_str() : nullptr); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    void Put(const char* value) { value ? setenv(name_, value, 1) : unsetenv(name_); }

    const char*                name_;
    std::optional<std::string> before_;
};

}  // namespace ombra::test
