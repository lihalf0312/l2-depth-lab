#include "book.hpp"
#include "net.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <charconv>
#include <iostream>
#include <memory>

namespace {
using namespace std::chrono_literals;
namespace asio = boost::asio;
using depth::Json;
using asio::use_awaitable;
struct DiskError : std::runtime_error { using std::runtime_error::runtime_error; };
struct Options {
    wire::Endpoint stream{"fstream.binance.com","443"}, rest{"fapi.binance.com","443"};
    std::string ca;
    int seconds = 30;
    bool service_stream = false;
};
int positive(const std::string& s, int maximum) {
    int v;
    auto [p,ec] = std::from_chars(s.data(),s.data()+s.size(),v);
    if (ec != std::errc{} || p != s.data()+s.size() || v < 1 || v > maximum)
        throw std::invalid_argument("invalid duration or port");
    return v;
}
struct CloseFile {
    void operator()(std::FILE* f) const { std::fclose(f); }
};
class Journal {
    std::unique_ptr<std::FILE,CloseFile> file_;
public:
    Journal(const char* path,const std::string& source)
        : file_(path ? std::fopen(path,"wx") : nullptr) {
        if (!path) return;
        if (!file_) throw DiskError("cannot create journal (new path required)");
        write(depth::header(source));
    }
    void write(const Json& r) {
        if (!file_) return;  // In service mode the supervisor owns bounded storage.
        auto line = r.dump() + "\n";
        if (std::fwrite(line.data(),1,line.size(),file_.get()) != line.size() || std::fflush(file_.get()) != 0)
            throw DiskError("journal write failed");
    }
};
struct Run {
    Options opts;
    asio::io_context io{1};
    asio::ssl::context tls{asio::ssl::context::tls_client};
    asio::steady_timer retry{io}, end{io};
    asio::signal_set signals{io,SIGINT,SIGTERM};
    Journal journal;
    depth::Book book;
    std::size_t diffs = 0, snapshots = 0, attempts = 0;
    bool done = false, ever_trusted = false, fatal = false;
    Run(Options conf,const char* path) : opts(std::move(conf)), journal(path,opts.ca.empty() ? "exchange":"synthetic") {
        if (opts.ca.empty()) tls.set_default_verify_paths();
        else tls.load_verify_file(opts.ca);
    }
    std::string dispatch(Json r) {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        r["recv_unix_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
        auto result = book.accept(r);
        journal.write(r);
        if (opts.service_stream)
            std::cout << Json{{"record",r},{"view",book.view(result)}}.dump() << std::endl;
        else std::cout << book.view(result).dump() << std::endl;
        ever_trusted |= book.trusted();
        diffs += r.at("kind") == "diff";
        snapshots += r.at("kind") == "snapshot";
        return result;
    }
};

// Each attempt owns both sockets. Late snapshot completions see inactive
// before reaching the journal or the next attempt's book.
struct Session : std::enable_shared_from_this<Session> {
    Run& run;
    wire::Connection net;
    asio::steady_timer read_timer, sync_timer;
    bool active = true, reached_live = false;
    std::string reason;
    explicit Session(Run& r) : run(r), net(r.io,r.tls), read_timer(r.io), sync_timer(r.io) {}
    asio::steady_timer::clock_type::time_point began = asio::steady_timer::clock_type::now();
    void trace(const char* name, Json props = Json::object()) {
        if (!run.opts.service_stream) return;
        props["control"] = name;
        props["attempt"] = run.attempts;
        props["elapsed_ms"] = std::chrono::duration<double,std::milli>(
            asio::steady_timer::clock_type::now() - began).count();
        std::cout << props.dump() << std::endl;
    }
    void stop(std::string why) {
        if (!active) return;
        active = false;
        reason = std::move(why);
        read_timer.cancel();
        sync_timer.cancel();
        net.cancel();
    }
    void arm(asio::steady_timer& timer,std::string why) {
        timer.expires_after(8s);
        timer.async_wait([s=shared_from_this(),why=std::move(why)](auto ec) {
            if (!ec) s->stop(why);
        });
    }
    void failed(std::exception_ptr error) {
        if (!active || !error) return;
        try { std::rethrow_exception(error); }
        catch (const wire::AccessError& e) { run.fatal = true; stop(e.what()); }
        catch (const DiskError& e) { run.fatal = true; stop(e.what()); }
        catch (const boost::system::system_error& e) { stop(e.code().message()); }
        catch (const std::exception& e) { stop(e.what()); }
    }
    void process(Json record) {
        auto status = run.dispatch(std::move(record));
        if (run.book.trusted() && !reached_live) {
            reached_live = true;
            trace("book_ready");
            sync_timer.cancel();
        }
        if (status == "gap" || status == "overflow" || status == "depth_exhausted") stop(status);
    }
    asio::awaitable<void> fetch() {
        if (!active) co_return;
        trace("snapshot_request");
        auto body = co_await net.snapshot(run.opts.rest);
        if (active) {
            trace("snapshot_received");
            process({{"kind","snapshot"},{"payload",Json::parse(body)}});
        }
    }
    asio::awaitable<void> listen() {
        arm(read_timer,"WSS connect timeout");
        co_await net.open(run.opts.stream);
        if (!active) co_return;
        trace("ws_ready");
        arm(sync_timer,"snapshot/bridge timeout");
        asio::co_spawn(run.io,fetch(),[s=shared_from_this()](std::exception_ptr e){ s->failed(e); });
        while (active) {
            arm(read_timer,"WSS read timeout");
            auto raw = co_await net.next();
            if (!active) break;
            auto frame = Json::parse(raw);
            if (frame.at("stream") != "btcusdt@depth") throw std::runtime_error("unexpected stream");
            process({{"kind","diff"},{"payload",std::move(frame.at("data"))}});
        }
    }
};
struct Collector {
    Run& run;
    std::shared_ptr<Session> session;
    void stop() {
        run.done = true;
        if (session) session->stop("shutdown");
        run.retry.cancel();
    }
    asio::awaitable<void> collect() {
        int backoff = 1;
        while (!run.done && !run.fatal) {
            ++run.attempts;
            session = std::make_shared<Session>(run);
            session->trace("connecting");
            try { co_await session->listen(); }
            catch (...) { session->failed(std::current_exception()); }
            if (session->active) session->stop("stream ended");
            std::cerr << "attempt " << run.attempts << ": " << session->reason << '\n';
            session->trace("attempt_end", {{"reason",session->reason},{"reached_live",session->reached_live}});
            run.dispatch({{"kind","reset"},{"reason",session->reason}});
            if (run.done || run.fatal) break;
            if (session->reached_live) backoff = 1;
            session->trace("retry_wait", {{"wait_ms",backoff*1000}});
            run.retry.expires_after(std::chrono::seconds(backoff));
            backoff = std::min(8,backoff*2);
            boost::system::error_code ec;
            co_await run.retry.async_wait(asio::redirect_error(use_awaitable,ec));
        }
    }
};
}
int main(int argc,char** argv) {
    try {
        if (argc < 2) throw std::invalid_argument("usage: l2-capture NEW_JOURNAL [--seconds N] [--fixture WSS_PORT HTTPS_PORT CA_PEM]");
        Options opts;
        opts.service_stream = std::string(argv[1]) == "--service-stream";

        for (int i=2;i<argc;++i) {
            std::string key(argv[i]);
            if (key == "--seconds" && i+1<argc) opts.seconds = positive(argv[++i],86400);
            else if (key == "--fixture" && i+3<argc) {
                opts.stream = {"localhost",std::to_string(positive(argv[++i],65535))};
                opts.rest = {"localhost",std::to_string(positive(argv[++i],65535))};
                opts.ca = argv[++i];
                if (opts.ca.empty()) throw std::invalid_argument("fixture requires a CA file");
            } else throw std::invalid_argument("unknown capture option");
        }
        if (opts.service_stream && argc != 2 && opts.ca.empty())
            throw std::invalid_argument("service stream options require a loopback fixture");
        const char* journal_path = opts.service_stream ? nullptr : argv[1];
        Run run(std::move(opts),journal_path);
        Collector collector{run,{}};
        if (!run.opts.service_stream || !run.opts.ca.empty()) {
            run.end.expires_after(std::chrono::seconds(run.opts.seconds));
            run.end.async_wait([&](auto ec){ if (!ec) collector.stop(); });
        }
        run.signals.async_wait([&](auto ec,int){ if (!ec) collector.stop(); });
        std::exception_ptr error;
        asio::co_spawn(run.io,collector.collect(),[&](std::exception_ptr e){
            error = e;
            collector.stop();
            run.signals.cancel();
            run.end.cancel();
        });
        run.io.run();
        if (error) std::rethrow_exception(error);
        std::cerr << "attempts=" << run.attempts << " diffs=" << run.diffs << " snapshots=" << run.snapshots
                  << " ever_trusted=" << run.ever_trusted << '\n';
        return run.ever_trusted && !run.fatal ? 0 : 2;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
