#include "../native/returnal_fast_pool.hpp"
#include <cassert>

int main() {
    returnal_fast::SharedBudget budget;
    for (int n=0; n<23; ++n) budget.observe(2, 16);
    assert(budget.helpers==3);
    budget.observe(2, 16);
    assert(budget.helpers==2);
    budget.observe(7, 16);
    assert(budget.helpers==2);
    budget.observe(7, 16);
    assert(budget.helpers==3);
    for (int n=0; n<96; ++n) budget.observe(2, 16);
    assert(budget.helpers==3);
    for (int n=0; n<24; ++n) budget.observe(2, 16);
    assert(budget.helpers==2);
    budget.observe(9, 16);
    assert(budget.helpers==3);
    budget.observe(2, 0);
    assert(budget.helpers==3 && !budget.hold);

    for (int threads : {1, 2, 4, 8}) {
        returnal_fast::ThreadPool pool(threads,true);
        const auto owner=std::this_thread::get_id();
        int seen=0;
        pool.small_job(true,[&] {
            pool.parallel_for([&](int i,int count) {
                assert(std::this_thread::get_id()==owner && i==seen && count==threads);
                ++seen;
            });
        });
        assert(seen==threads && pool.worker_wakes()==0);
        try {
            pool.small_job(true,[]{ throw 1; });
        } catch(int) {}
        pool.parallel_for([](int,int){});
        assert(pool.inline_batches()==(threads>1?1:0));
        assert(pool.batches()==(threads>1?2:0));
        for (int pass=0; pass<1000; ++pass) {
            pool.set_share_cpu(pass%100 < 80);
            std::atomic<int> visits[8];
            for (auto& v : visits) v.store(0);
            pool.parallel_for([&](int i, int count) {
                assert(count==threads && i>=0 && i<count);
                if ((i + pass)%5==0) std::this_thread::yield();
                ++visits[i];
            });
            for (int i=0; i<threads; ++i) assert(visits[i]==1);
            bool reduced=pool.observe_shared_cost(2,16);
            assert(reduced==(threads>=4 && pass%100>=23 && pass%100<80));
        }
    }
}
