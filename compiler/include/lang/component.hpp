#pragma once
#include "lang/interpreter.hpp"
#include <chrono>
#include <memory>

namespace lang {
enum class ComponentRetention { OneShot, Cold, Pinned };

// Inspect the exported contract without loading or running the library.
void check_component(const Function& expected,const std::string& path);

class NativeComponent {
public:
    // The path names a trusted native library. The verified function supplies
    // the expected boundary contract. A new instance can accept a new image.
    NativeComponent(const Function& expected, std::string path,
                    ComponentRetention retention=ComponentRetention::OneShot,
                    std::chrono::milliseconds idle=std::chrono::seconds(30));
    ~NativeComponent();
    NativeComponent(const NativeComponent&)=delete;
    NativeComponent& operator=(const NativeComponent&)=delete;

    Value execute(const std::vector<Value>& arguments, ExecutionLimits limits={},
                  ExecutionMetrics* metrics=nullptr, const new_lang_console_sink* sink=nullptr);
    // Releases an idle Cold image. A running invocation retains its own lease.
    bool collect_idle();
    bool loaded() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
