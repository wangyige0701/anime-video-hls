// hls_ts_worker.h

#include <napi.h>
#include <Hls.h>

#include <functional>
#include <memory>

class TsWorker : public Napi::AsyncWorker {
public:
    TsWorker(
        Napi::Env env,
        std::shared_ptr<Hls> hls,
        int index,
        Napi::Promise::Deferred deferred,
        std::function<void(Napi::Env)> completion
    ) : Napi::AsyncWorker(env), hls(std::move(hls)), index(index), deferred(deferred), completion(std::move(completion)) {}

    void Execute() override {
        data = hls->ts(index);
    }

    void OnOK() override {
        try {
            auto buffer = Napi::Buffer<uint8_t>::Copy(
                Env(),
                data.data(),
                data.size()
            );
            deferred.Resolve(buffer);
        } catch (const Napi::Error& error) {
            deferred.Reject(error.Value());
        } catch (const std::exception& error) {
            deferred.Reject(Napi::Error::New(Env(), error.what()).Value());
        }
        // 先把 TS Buffer 交给 JS，再释放调度槽位；这样 destroy() 的 Promise 表示任务结果已完成交付。
        finish();
    }

    void OnError(const Napi::Error& error) override {
        finish();
        deferred.Reject(error.Value());
    }

    void OnWorkComplete(Napi::Env env, napi_status status) override {
        // 调度器自身不会取消任务；这里仍处理取消分支，防止槽位和 destroy() Promise 永远无法完成。
        if (status == napi_cancelled) {
            finish();
            deferred.Reject(Napi::Error::New(env, "TS generation was cancelled").Value());
        }
        Napi::AsyncWorker::OnWorkComplete(env, status);
    }

private:
    void finish() {
        if (finished) {
            return;
        }
        finished = true;
        completion(Env());
    }

    std::shared_ptr<Hls> hls;
    int index;
    std::vector<uint8_t> data;
    Napi::Promise::Deferred deferred;
    std::function<void(Napi::Env)> completion;
    bool finished = false;
};
