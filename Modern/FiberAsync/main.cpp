#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <iostream>

struct Request
{
    void* scheduler = nullptr;
    HANDLE timer = nullptr;
    bool waiting = false;
    bool completed = false;
};

void PrintError(const char* operation)
{
    const DWORD error = GetLastError();
    std::cerr << operation << " failed: " << error << '\n';
}

void WINAPI ProcessRequest(void* parameter)
{
    auto& request = *static_cast<Request*>(parameter);

    LARGE_INTEGER delay{};
    delay.QuadPart = -10'000'000;
    if (!SetWaitableTimer(request.timer, &delay, 0, nullptr, nullptr, FALSE))
    {
        PrintError("SetWaitableTimer");
    }
    else
    {
        std::cout << "Request: yielding until simulated I/O completes\n";
        request.waiting = true;
        SwitchToFiber(request.scheduler);

        std::cout << "Request: resumed and completed\n";
        request.completed = true;
    }

    SwitchToFiber(request.scheduler);
}

int main()
{
    // Fiber 학습. Fiber 자체는 C++ 20 이 아니라 WINAPI 형태로 30년 전에 만들어졌다.
    Request request;
    request.scheduler = ConvertThreadToFiber(nullptr);
    if (!request.scheduler)
    {
        PrintError("ConvertThreadToFiber");
        return 1;
    }

    request.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (!request.timer)
    {
        PrintError("CreateWaitableTimerW");
        ConvertFiberToThread();
        return 1;
    }

    void* fiber = CreateFiber(0, ProcessRequest, &request);
    if (!fiber)
    {
        PrintError("CreateFiber");
        CloseHandle(request.timer);
        ConvertFiberToThread();
        return 1;
    }

    SwitchToFiber(fiber);
    if (request.waiting)
    {
        std::cout << "Scheduler: processing another message\n";
        if (WaitForSingleObject(request.timer, INFINITE) == WAIT_OBJECT_0)
        {
            SwitchToFiber(fiber);
        }
        else
        {
            PrintError("WaitForSingleObject");
        }
    }

    DeleteFiber(fiber);
    CloseHandle(request.timer);
    ConvertFiberToThread();
    return request.completed ? 0 : 1;
}
