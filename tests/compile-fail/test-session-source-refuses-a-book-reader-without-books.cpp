// expect: this source's stream carries no books
#include <algotradelib/live>
#include <algotradelib/mock>

using namespace algotradelib;

struct ReadsTop {
  static constexpr bool reads_top_of_book = true;

  template <class Ctx>
  void on_bar(Ctx&, const strategy::BarEvent&) {}
};

using Session = BlockingSession<mock::MockClient>;
using TopRunner = runner::Runner<ReadsTop, Session::Caps, Session::BrokerTag, live::SessionExecutor<Session>>;

void poll(Session& session, TopRunner& runner_instance) {
  live::SessionSource<Session> source(session, {});
  static_cast<void>(source.poll(runner::PollKind::BARS, runner_instance));
}
