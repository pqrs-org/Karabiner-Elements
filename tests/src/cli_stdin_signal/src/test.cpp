#include "interruptible_line_reader.hpp"
#include <boost/ut.hpp>
#include <chrono>
#include <csignal>
#include <thread>
#include <vector>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using namespace std::chrono_literals;

  "interruptible_line_reader.eof"_test = [] {
    int fds[2];
    expect(pipe(fds) == 0);

    std::string first_line(5000, 'x');
    auto input = first_line + "\nsecond";
    expect(write(fds[1], input.data(), input.size()) == input.size());
    close(fds[1]);

    std::atomic_int termination_signal{0};
    std::vector<std::string> lines;
    auto result = krbn::cli::interruptible_line_reader::read_lines(fds[0], termination_signal, [&](const auto& line) {
      lines.push_back(line);
    });

    close(fds[0]);

    expect(result == krbn::cli::interruptible_line_reader::result::end_of_input);
    expect(lines == std::vector<std::string>{first_line, "second"});
  };

  "interruptible_line_reader.signal_while_waiting"_test = [] {
    int fds[2];
    expect(pipe(fds) == 0);

    std::atomic_int termination_signal{0};
    std::thread notifier([&] {
      std::this_thread::sleep_for(20ms);
      termination_signal = SIGINT;
    });

    auto result = krbn::cli::interruptible_line_reader::read_lines(fds[0], termination_signal, [](const auto&) {});

    notifier.join();
    close(fds[0]);
    close(fds[1]);

    expect(result == krbn::cli::interruptible_line_reader::result::interrupted);
  };

  "interruptible_line_reader.signal_with_partial_line"_test = [] {
    int fds[2];
    expect(pipe(fds) == 0);

    const char input[] = "partial";
    expect(write(fds[1], input, sizeof(input) - 1) == sizeof(input) - 1);

    std::atomic_int termination_signal{0};
    std::thread notifier([&] {
      std::this_thread::sleep_for(20ms);
      termination_signal = SIGTERM;
    });

    std::vector<std::string> lines;
    auto result = krbn::cli::interruptible_line_reader::read_lines(fds[0], termination_signal, [&](const auto& line) {
      lines.push_back(line);
    });

    notifier.join();
    close(fds[0]);
    close(fds[1]);

    expect(result == krbn::cli::interruptible_line_reader::result::interrupted);
    expect(lines.empty());
  };
}
