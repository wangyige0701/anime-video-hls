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
        std::vector<uint8_t>* data_owner = nullptr;
        try {
            Napi::Buffer<uint8_t> buffer;
            if (data.empty()) {
                buffer = Napi::Buffer<uint8_t>::Copy(Env(), data.data(), data.size());
            } else {
                // 未命中 Node 缓存时，把 Worker 的 vector 所有权交给外部 Buffer，避免再复制整段 TS 数据。
                // NewOrCopy 在运行时禁止外部 Buffer 的环境会自动复制，并立即调用相同的 finalizer 释放 data_owner。
                data_owner = new std::vector<uint8_t>(std::move(data));
                buffer = Napi::Buffer<uint8_t>::NewOrCopy(
                    Env(),
                    data_owner->data(),
                    data_owner->size(),
                    [](Napi::Env, uint8_t*, std::vector<uint8_t>* owner) {
                        delete owner;
                    },
                    data_owner
                );
                data_owner = nullptr;
            }
            deferred.Resolve(buffer);
        } catch (const Napi::Error& error) {
            delete data_owner;
            deferred.Reject(error.Value());
        } catch (const std::exception& error) {
            delete data_owner;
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
