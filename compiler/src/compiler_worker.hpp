#pragma once
#include <cstddef>
#include <exception>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#include <climits>
#else
#include <pthread.h>
#endif

namespace lang::compiler_stack {
// The caller owns the job. A successful launch must always be joined,
// including on error, before any references captured by the job can expire.
template<class Job>
bool run_worker(std::size_t bytes, Job& job) {
#ifdef _WIN32
    if (bytes > UINT_MAX) return false;
    struct Worker {
        static unsigned __stdcall start(void* data) {
            (*static_cast<Job*>(data))();
            return 0;
        }
    };
    auto handle = reinterpret_cast<HANDLE>(_beginthreadex(
        nullptr, static_cast<unsigned>(bytes), Worker::start, &job,
        STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    if (!handle) return false;
    if (WaitForSingleObject(handle, INFINITE) != WAIT_OBJECT_0) std::terminate();
    CloseHandle(handle);
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) return false;
    pthread_t thread;
    const int error = pthread_attr_setstacksize(&attr, bytes) ||
        pthread_create(&thread, &attr, [](void* data) -> void* {
            (*static_cast<Job*>(data))();
            return nullptr;
        }, &job);
    pthread_attr_destroy(&attr);
    if (error) return false;
    if (pthread_join(thread, nullptr)) std::terminate();
#endif
    return true;
}
}
