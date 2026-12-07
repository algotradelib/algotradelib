// expect: this source's stream carries no books
// Deliberately does not compile. `session-source-refuses-a-book-reader-without-books` builds this file and passes only
// when the diagnostic is SessionSource's assertion: a strategy reading the top of the book polled through a source
// whose stream carries no books would take every bar without one.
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
