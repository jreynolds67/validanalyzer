// Input stalls (no units at all): what does the web status show?
#include "valid/gen/loopback.hpp"
#include "valid/service.hpp"
#include "valid/web.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace valid;
struct Stalling : source::Source {
    gen::LoopbackSource& in; long long n = 0, stall_at; const std::atomic<bool>& stop;
    Stalling(gen::LoopbackSource& s, long long at, const std::atomic<bool>& st) : in(s), stall_at(at), stop(st) {}
    profile::InputFormat format() const override { return in.format(); }
    std::string describe() const override { return "stalling"; }
    const char* source_class() const override { return "generator"; }
    source::Unit next() override {
        if (n >= stall_at) { while (!stop.load() && !interrupted()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            source::Unit u; u.text = "stopped"; return u; }
        auto u = in.next(); if (u.kind == source::Unit::Kind::Frame) ++n; return u;
    }
};
int main(int argc, char** argv) {
    auto cfg = service::load_config(argv[1]);
    std::atomic<bool> stop{false};
    gen::LoopbackOptions o; o.realtime = true;
    gen::LoopbackSource lb(cfg.generator, o);
    Stalling src(lb, atoll(argv[2]), stop);
    web::Server web(cfg.web); web.start();
    std::vector<std::ostream*> out;
    std::thread th([&] { service::run(cfg, src, out, stop, &web); });
    std::this_thread::sleep_for(std::chrono::seconds(atoi(argv[3])));
    stop = true; src.interrupt(); th.join();
}
