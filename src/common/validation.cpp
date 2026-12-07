#include "lob/validation.hpp"

#include "lob/enum_tokens.hpp"

namespace lob {
namespace {

RejectCode check_limit_price(Price price, const InstrumentConfig& instrument) noexcept {
  if (price <= 0) return RejectCode::InvalidPrice;
  if (price < instrument.min_price || price > instrument.max_price) {
    return RejectCode::PriceOutOfBand;
  }
  return RejectCode::None;
}

RejectCode check_qty(Qty qty, const InstrumentConfig& instrument) noexcept {
  if (qty <= 0) return RejectCode::InvalidQty;
  if (qty > instrument.max_order_qty) return RejectCode::QtyTooLarge;
  return RejectCode::None;
}

}  // namespace

RejectCode check_new_order_fields(const NewOrder& order,
                                  const InstrumentConfig& instrument) noexcept {
  if (!is_known(order.side)) return RejectCode::InvalidSide;
  if (!is_known(order.type)) return RejectCode::InvalidOrderType;
  if (!is_known(order.tif)) return RejectCode::UnsupportedTif;

  const bool market = order.type == OrderType::Market;
  if (market && order.tif != Tif::Ioc) return RejectCode::MarketNotIoc;
  if (market) {
    if (order.price != 0) return RejectCode::InvalidPrice;
  } else if (const RejectCode code = check_limit_price(order.price, instrument);
             code != RejectCode::None) {
    return code;
  }
  if (const RejectCode code = check_qty(order.qty, instrument); code != RejectCode::None) {
    return code;
  }
  if (order.post_only && (market || order.tif != Tif::Gtc)) {
    return RejectCode::PostOnlyNotAllowed;
  }
  return RejectCode::None;
}

RejectCode check_replace_fields(const Replace& replace,
                                const InstrumentConfig& instrument) noexcept {
  if (const RejectCode code = check_limit_price(replace.price, instrument);
      code != RejectCode::None) {
    return code;
  }
  return check_qty(replace.qty, instrument);
}

}  // namespace lob
