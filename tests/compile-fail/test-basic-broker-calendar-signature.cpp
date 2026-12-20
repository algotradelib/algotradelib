// expect: Operations::calendar must be one public non-template member function|has_calendar_range and has_calendar_sessions need Operations::calendar
// variants: 1 2
// Deliberately does not compile: a calendar read as absent would leave a run without it unseen. An overloaded member
// (1) and a session flag without a calendar (2) are refused.
#include <algotradelib/adapter>
#include <algotradelib/broker>

using namespace algotradelib;

struct Operations {
  static constexpr std::string_view name = "probe";
  static constexpr bool has_buying_power = false;
  static constexpr bool unique_order_references = false;
  Result<QuoteSnapshot> quote(const InstrumentId&);
  Result<BarSeries> bars(const BarQuery&);
  Result<HoldingsSnapshot> holdings();
  Result<Instrument> instrument(const InstrumentId&);
  Result<std::string> place(const OrderRequest&);
  std::optional<BrokerError> cancel(const std::string&, const OrderRequest&);
  Result<std::vector<OrderSnapshot>> working_orders();
  Result<std::vector<OrderSnapshot>> order_history(const Date&, const Date&);
#if ATL_PROBE_VARIANT == 1
  Result<TradingCalendar> calendar(Country, const std::optional<Date>&);
  Result<TradingCalendar> calendar(Country);
#elif ATL_PROBE_VARIANT == 2
  static constexpr bool has_calendar_sessions = true;
#endif
};

ATL_ASSERT_BROKER(adapter::BasicBroker<Operations>);
