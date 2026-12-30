#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>

class DeviceHandoff {
public:
    class NpuTurn {
    public:
        NpuTurn(DeviceHandoff& owner,bool enabled):owner_(enabled?&owner:nullptr){
            if(owner_){std::lock_guard<std::mutex> lock(owner_->state_);++owner_->pending_;}
        }
        NpuTurn(const NpuTurn&)=delete;
        NpuTurn& operator=(const NpuTurn&)=delete;
        void acquired(){
            if(!owner_)return;
            std::unique_lock<std::mutex> lock(owner_->state_);
            owner_->changed_.wait(lock,[this]{return !owner_->active_;});
            --owner_->pending_;owner_->active_=true;acquired_=true;
            owner_->changed_.notify_all();
        }
        ~NpuTurn(){
            if(!owner_)return;
            std::lock_guard<std::mutex> lock(owner_->state_);
            if(acquired_)owner_->active_=false;else --owner_->pending_;
            owner_->changed_.notify_all();
        }
    private:
        DeviceHandoff* owner_;
        bool acquired_{false};
    };
    bool is_open() const {return open_.load();}
    bool should_yield(bool compute_lease){
        std::lock_guard<std::mutex> lock(state_);
        return pending_>0||(compute_lease&&!open_.load());
    }
    void open_compute(){
        std::lock_guard<std::mutex> lock(state_);closed_=false;closing_.store(false);open_.store(true);
        changed_.notify_all();
    }
    void request_close(){closing_.store(true);open_.store(false);}
    void closed_compute(){
        std::lock_guard<std::mutex> lock(state_);closed_=true;closing_.store(false);changed_.notify_all();
    }
    void wait_owner(std::unique_lock<std::mutex>& session,bool require_closed=false){
        if(!closing_.load()&&(!require_closed||!open_.load()))return;
        session.unlock();
        {std::unique_lock<std::mutex> lock(state_);changed_.wait(lock,[this]{return closed_;});}
        session.lock();
    }
    void yield_to_npu(std::unique_lock<std::mutex>& session){
        session.unlock();
        {std::unique_lock<std::mutex> lock(state_);
            changed_.wait(lock,[this]{return (open_.load()&&!closing_.load())||(!pending_&&!active_);});}
        session.lock();wait_owner(session);
    }
private:
    std::mutex state_;
    std::condition_variable changed_;
    std::atomic<bool> open_{false},closing_{false};
    bool closed_{true},active_{false};
    unsigned pending_{0};
};
