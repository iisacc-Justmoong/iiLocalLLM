#include "QtEventWait.h"
#include "service/LocalIpcServer.h"
#include "service/Scheduler.h"
#include "service/Service.h"
#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QUuid>
#include <atomic>

using namespace iiLocalLLM;
using iiLocalLLM::detail::Scheduler;
using namespace std::chrono_literals;

/// Fail in both places an extension can return control to Qt. The last
/// request deliberately reuses the same identifiers to expose leaked slots.
class FailingRpc final : public RpcHandler {
public:
    RpcHandle dispatch(QString method, QJsonObject, QString, RpcEventCallback) override
    {
        if (method == "throw") throw 11;
        std::promise<QJsonValue> promise;
        if (method == "async") promise.set_exception(std::make_exception_ptr(12));
        else promise.set_value(QJsonValue("ready"));
        return {"single", {}, promise.get_future().share()};
    }
};

/// All work is local. The invalid request never reaches an inference runtime.
/// A barrier makes owner release happen after the submitting call has returned.
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    iillm_ctest::CTestRunner runner;
    runner.run("anExceptionOnlyRetiresItsOwnDelivery", [] {
        Scheduler closed(1);
        closed.shutdown();
        int admissions = 0;
        closed.enqueue({}, [] {}, [&](Error error) {
            if (error.code() == ErrorCode::ShuttingDown) ++admissions;
            throw std::runtime_error("rejected observer");
        });
        CTEST_COMPARE(admissions, 1);
        std::atomic<int> rejected{}, cancelled{}, exitCount{}, deadlines{}, maintenance{};
        Scheduler worker(8, [&] { ++exitCount; throw 1; },
                         [&] { ++maintenance; throw std::runtime_error("cleanup failed"); },
                         [&]() -> std::optional<Scheduler::Deadline> {
                             ++deadlines;
                             throw 2;
                         });
        worker.enqueue({}, [] { throw 3; }, [&](Error error) {
            if (error.code() == ErrorCode::RuntimeFailure) ++rejected;
            throw 4;
        });
        CancellationToken stop;
        stop.cancel();
        worker.enqueue(stop, [] { throw 5; }, [&](Error error) {
            if (error.code() == ErrorCode::Cancelled) ++cancelled;
            throw 6;
        });
        auto next = worker.submit([](const auto &) { return 17; });
        CTEST_CHECK(next.wait_for(5s) == std::future_status::ready);
        CTEST_COMPARE(next.get(), 17);
        worker.shutdown();
        CTEST_COMPARE(exitCount.load(), 1);
        CTEST_COMPARE(cancelled.load(), 1);
        CTEST_COMPARE(rejected.load(), 1);
        CTEST_CHECK(maintenance.load() >= 2);
        CTEST_CHECK(deadlines.load() >= 1);

        QTemporaryDir root;
        CTEST_CHECK(root.isValid());
        ServiceOptions options;
        options.modelsDirectory = root.filePath("Models");
        auto service = std::make_unique<Service>(options);
        std::promise<void> returned;
        auto submitted = returned.get_future().share();
        auto handle = service->chat(ChatRequest{}, [&](const StreamEvent &event) {
            if (event.kind != StreamEventKind::Finished) return;
            submitted.wait();
            service.reset();
            throw 7;
        });
        returned.set_value();
        CTEST_CHECK(handle.result.wait_for(5s) == std::future_status::ready);
        CTEST_CHECK(handle.result.get().errorCode != ErrorCode::None);
        CTEST_CHECK(!service);
    });
    runner.run("rpcReleasesTheFailedRequestBeforeTheNextDelivery", [] {
        QTemporaryDir root;
        CTEST_CHECK(root.isValid());
        ServiceOptions options;
        options.modelsDirectory = root.filePath("Models");
        Service service(options);
        LocalIpcServer server(service);
        server.setRpcHandler(std::make_shared<FailingRpc>());
        const auto name = QDir::temp().filePath("rpc-" + QUuid::createUuid().toString(QUuid::Id128).first(8));
        CTEST_CHECK_MESSAGE(server.listen(name), qPrintable(server.errorString()));
        QLocalSocket socket;
        socket.connectToServer(name);
        CTEST_CHECK(iillm_ctest::waitFor([&] { return socket.state() == QLocalSocket::ConnectedState; }, 5000));
        for (const QString method : {"throw", "async", "ok"}) {
            const auto packet = QJsonDocument(QJsonObject{{"id", "same"}, {"method", method},
                                                          {"params", QJsonObject{}}}).toJson(QJsonDocument::Compact) + '\n';
            CTEST_COMPARE(socket.write(packet), packet.size());
            if (method != "throw") {
                CTEST_CHECK(iillm_ctest::waitFor([&] { return socket.canReadLine(); }, 5000));
                const auto accepted = QJsonDocument::fromJson(socket.readLine()).object();
                CTEST_COMPARE(accepted.value("event").toString(), QStringLiteral("accepted"));
            }
            CTEST_CHECK(iillm_ctest::waitFor([&] { return socket.canReadLine(); }, 5000));
            const auto reply = QJsonDocument::fromJson(socket.readLine()).object();
            CTEST_COMPARE(reply.value("id").toString(), QStringLiteral("same"));
            if (method == "ok") CTEST_COMPARE(reply.value("result").toString(), QStringLiteral("ready"));
            else CTEST_COMPARE(reply.value("error").toObject().value("code").toString(), QStringLiteral("runtime_failure"));
        }
    });
    return runner.result();
}
