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

    // 本函数运行在 libuv 线程池里，只能调用原生层接口；任何 JS 值都必须留到 OnOK/OnError 处理。
    void Execute() override {
        data = hls->ts(index);
    }

    void OnOK() override {
        std::vector<uint8_t>* data_owner = nullptr;
        try {
            Napi::Buffer<uint8_t> buffer;
            if (data.empty()) {
                // 分片不存在或生成失败时 data 为空：返回 0 长度 Buffer 并正常 resolve，
                // 由 Node 层按长度判断结果，不在这里把它变成异常。
                buffer = Napi::Buffer<uint8_t>::Copy(Env(), data.data(), data.size());
            } else {
                // 未命中 Node 缓存时，把 Worker 的 vector 所有权直接交给 Buffer，省掉一次整段 TS 复制。
                // NewOrCopy 先尝试 napi_create_external_buffer，让 Buffer 直接引用这块内存；
                // 若运行环境禁止外部 Buffer（该调用返回 napi_no_external_buffers_allowed，
                // 常见于受限或嵌入式 Node 运行时），它退化为复制一份数据再返回 Buffer。
                //
                // 两条路径都恰好调用一次下面的 finalizer：外部内存路径在 Buffer 被回收时调用，
                // 复制路径在复制完成后立即调用。所以 data_owner 的所有权转移与走哪条路径无关，
                // 调用方不需要判断，也不会因为退化路径而泄漏。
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
