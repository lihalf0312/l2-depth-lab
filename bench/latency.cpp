#include "book.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;
using depth::Json;
struct Item {
    std::string line;
    Json parsed, expected;
};
struct Sample {
    int round;
    std::size_t index;
    bool parse;
    long long ns;
};
int main(int argc, char** argv) {
    try {
        if (argc != 4) throw std::runtime_error("usage: l2-bench JOURNAL OBSERVED OUTPUT.csv");
        std::ifstream journal(argv[1]), observed(argv[2]);
        std::string line, expected;
        if (!std::getline(journal,line)) throw std::runtime_error("missing header");
        depth::check_header(Json::parse(line));
        std::vector<Item> items;
        while (std::getline(journal,line)) {
            if (!std::getline(observed,expected)) throw std::runtime_error("missing observed row");
            items.push_back({line,Json::parse(line),Json::parse(expected)});
        }
        if (items.empty() || std::getline(observed,expected)) throw std::runtime_error("trace length");
        constexpr int warmup = 5, rounds = 64;
        std::vector<Sample> samples;
        samples.reserve(rounds*2*items.size());
        for (int round = -warmup; round < rounds; ++round) {
            for (int lane=0; lane<2; ++lane) {
                // Alternate lane order. Reconstruct every sequence from a fresh book.
                const bool parse = ((round+warmup+lane)%2 == 0);
                depth::Book book;
                for (std::size_t index=0; index<items.size(); ++index) {
                    const auto& item = items[index];
                    Json decoded;
                    auto begin = Clock::now();
                    if (parse) decoded = Json::parse(item.line);
                    auto result = book.accept(parse ? decoded : item.parsed);
                    auto end = Clock::now();
                    if (book.view(result) != item.expected) throw std::runtime_error("quote mismatch");
                    if (round >= 0) {
                        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end-begin).count();
                        samples.push_back({round,index,parse,ns});
                    }
                }
            }
        }
        std::ofstream out(argv[3]);
        out << "round,row,mode,result,ns\n";
        for (const auto& s : samples)
            out << s.round << ',' << s.index << ',' << (s.parse?"parse_apply":"apply") << ','
                << items[s.index].expected.at("result").get<std::string>() << ',' << s.ns << '\n';
        out.close();
        if (!out) throw std::runtime_error("CSV write failed");
        std::cout << rounds << " measured rounds, " << samples.size() << " timed calls\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
