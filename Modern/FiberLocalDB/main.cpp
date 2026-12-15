#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sql.h>
#include <sqlext.h>

#include <condition_variable>
#include <exception>
#include <iostream>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>

struct OdbcHandle
{
    SQLSMALLINT type;
    SQLHANDLE value = SQL_NULL_HANDLE;

    OdbcHandle(SQLSMALLINT handleType, SQLHANDLE parent) : type{handleType}
    {
        if (!SQL_SUCCEEDED(SQLAllocHandle(type, parent, &value)))
            throw std::runtime_error("SQLAllocHandle failed");
    }

    ~OdbcHandle()
    {
        SQLFreeHandle(type, value);
    }

    OdbcHandle(const OdbcHandle&) = delete;
    OdbcHandle& operator=(const OdbcHandle&) = delete;

    void Check(SQLRETURN result, const char* operation) const
    {
        if (SQL_SUCCEEDED(result))
            return;

        SQLCHAR state[6]{};
        SQLCHAR message[512]{};
        SQLINTEGER nativeError{};
        SQLSMALLINT length{};
        SQLGetDiagRecA(type, value, 1, state, &nativeError, message, sizeof(message), &length);
        throw std::runtime_error(std::string(operation) + ": " +
                                 reinterpret_cast<const char*>(message));
    }
};

int ReadDatabase(SQLCHAR* query)
{
    OdbcHandle env{SQL_HANDLE_ENV, SQL_NULL_HANDLE};
    env.Check(SQLSetEnvAttr(env.value, SQL_ATTR_ODBC_VERSION,
                            reinterpret_cast<SQLPOINTER>(SQL_OV_ODBC3), 0), "SQLSetEnvAttr");

    OdbcHandle connection{SQL_HANDLE_DBC, env.value};
    connection.Check(SQLSetConnectAttr(connection.value, SQL_LOGIN_TIMEOUT,
                                        reinterpret_cast<SQLPOINTER>(5), 0), "SQLSetConnectAttr");
    SQLCHAR connectionString[] =
        "Driver={ODBC Driver 17 for SQL Server};Server=(localdb)\\MSSQLLocalDB;"
        "Database=master;Trusted_Connection=yes;";
    connection.Check(SQLDriverConnectA(connection.value, nullptr, connectionString, SQL_NTS,
                                        nullptr, 0, nullptr, SQL_DRIVER_NOPROMPT), "SQLDriverConnect");
    struct Disconnect
    {
        SQLHDBC connection;
        ~Disconnect() { SQLDisconnect(connection); }
    } disconnect{connection.value};

    OdbcHandle statement{SQL_HANDLE_STMT, connection.value};
    statement.Check(SQLExecDirectA(statement.value, query, SQL_NTS), "SQLExecDirect");

    SQLSMALLINT columns{};
    statement.Check(SQLNumResultCols(statement.value, &columns), "SQLNumResultCols");
    while (columns == 0)
    {
        statement.Check(SQLMoreResults(statement.value), "SQLMoreResults");
        statement.Check(SQLNumResultCols(statement.value, &columns), "SQLNumResultCols");
    }

    statement.Check(SQLFetch(statement.value), "SQLFetch");
    SQLINTEGER value{};
    SQLLEN indicator{};
    statement.Check(SQLGetData(statement.value, 1, SQL_C_SLONG, &value,
                               sizeof(value), &indicator), "SQLGetData");
    return value;
}

struct Request
{
    char id;
    SQLCHAR* query;
    void* scheduler = nullptr;
    void* fiber = nullptr;
    int result = 0;
    std::exception_ptr error;
    bool completed = false;
    std::jthread worker;
};

struct CompletionQueue
{
    std::mutex mutex;
    std::condition_variable ready;
    std::queue<Request*> requests;

    void Publish(Request& request)
    {
        {
            const std::lock_guard lock{mutex};
            requests.push(&request);
        }
        ready.notify_one();
    }

    Request& Take()
    {
        std::unique_lock lock{mutex};
        ready.wait(lock, [this] { return !requests.empty(); });
        Request& request = *requests.front();
        requests.pop();
        return request;
    }
};

struct RequestContext
{
    Request& request;
    CompletionQueue& completions;
};

void WINAPI ProcessRequest(void* parameter)
{
    // Fiber 는 반환하지 않기 때문에 함수 지역변수가 살아있다.
    auto& context = *static_cast<RequestContext*>(parameter);
    auto& request = context.request;
    try
    {
        request.worker = std::jthread([&context] {
            auto& pending = context.request;
            try
            {
                pending.result = ReadDatabase(pending.query);
            }
            catch (...)
            {
                pending.error = std::current_exception();
            }
            context.completions.Publish(pending);
        });
        std::cout << "Request " << request.id << ": yielded while SQL runs\n";
        SwitchToFiber(request.scheduler);

        if (request.error)
            std::rethrow_exception(request.error);

        std::cout << "Request " << request.id << ": resumed, SQL result = "
                  << request.result << '\n';
        request.completed = true;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Request " << request.id << ": " << error.what() << '\n';
    }

    SwitchToFiber(request.scheduler);
}

int main()
{
    void* scheduler = ConvertThreadToFiber(nullptr);
    if (!scheduler)
    {
        const DWORD error = GetLastError();
        std::cerr << "ConvertThreadToFiber failed: " << error << '\n';
        return 1;
    }

    CompletionQueue completions;
    // WAITFOR DELAY '00:00:02' 은 이 SQL 쿼리에서 다음 문장을 실행하기 전에 2초 기다리라는 뜻.
    SQLCHAR slowQuery[] = "WAITFOR DELAY '00:00:02'; SELECT 41 AS SampleValue;";
    SQLCHAR fastQuery[] = "WAITFOR DELAY '00:00:01'; SELECT 42 AS SampleValue;";
    Request requests[]{{'A', slowQuery, scheduler}, {'B', fastQuery, scheduler}};
    RequestContext contexts[]{{requests[0], completions}, {requests[1], completions}};

    int pendingCount = 0;
    for (auto& context : contexts)
    {
        auto& request = context.request;
        request.fiber = CreateFiber(0, ProcessRequest, &context);
        if (!request.fiber)
        {
            const DWORD error = GetLastError();
            std::cerr << "CreateFiber failed: " << error << '\n';
            continue;
        }

        SwitchToFiber(request.fiber);
        if (request.worker.joinable())
            ++pendingCount;
    }

    std::cout << "Scheduler: processed another message\n";
    for (int i = 0; i < pendingCount; ++i)
    {
        Request& completed = completions.Take();
        SwitchToFiber(completed.fiber);
    }

    for (auto& request : requests)
    {
        if (request.worker.joinable())
            request.worker.join();
        if (request.fiber)
            DeleteFiber(request.fiber);
    }

    ConvertFiberToThread();
    return requests[0].completed && requests[1].completed ? 0 : 1;
}
