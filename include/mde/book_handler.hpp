#pragma once

#include "mde/itch.hpp"
#include "mde/order_book.hpp"

namespace mde {

// Feeds decoded ITCH messages into the books. The file replay, the multicast receiver and
// the benchmarks all use it, so every path builds books the same way.
template <class Books>
struct BasicBookHandler : itch::NullHandler {
    explicit BasicBookHandler(Books& b) : books(b) {}

    void on_stock_directory(const itch::StockDirectory& m) { books.set_symbol(m.h.locate, itch::trim(m.stock)); }
    void on_add(const itch::AddOrder& m) { books.add(m.h.locate, m.order_ref, m.side, m.shares, m.price); }
    void on_executed(const itch::OrderExecuted& m) { books.execute(m.order_ref, m.shares); }
    void on_executed_with_price(const itch::OrderExecutedWithPrice& m) { books.execute(m.order_ref, m.shares); }
    void on_cancel(const itch::OrderCancel& m) { books.cancel(m.order_ref, m.shares); }
    void on_delete(const itch::OrderDelete& m) { books.remove(m.order_ref); }
    void on_replace(const itch::OrderReplace& m) { books.replace(m.original_ref, m.new_ref, m.shares, m.price); }

    Books& books;
};

using BookHandler = BasicBookHandler<OrderBookSet>;

}  // namespace mde
