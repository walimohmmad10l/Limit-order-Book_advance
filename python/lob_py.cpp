#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "lob/types.hpp"
#include "lob/v3_bitmap_book.hpp"

#include <memory>
#include <new>
#include <vector>

namespace {

using namespace lob;

struct PyOrderBookObject {
    PyObject_HEAD
    V3BitmapOrderBook* book;
    VectorTradeSink* sink;
};

void PyOrderBook_dealloc(PyObject* raw_self) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    delete self->book;
    delete self->sink;
    Py_TYPE(raw_self)->tp_free(raw_self);
}

int PyOrderBook_init(PyObject* raw_self, PyObject* args, PyObject* kwds) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    long long min_price = 1;
    long long max_price = 200'000;
    unsigned long long max_orders = 500'000;
    static const char* kwlist[] = {"min_price", "max_price", "max_orders", nullptr};

    if (!PyArg_ParseTupleAndKeywords(
            args, kwds, "|LLK", const_cast<char**>(kwlist),
            &min_price, &max_price, &max_orders)) {
        return -1;
    }
    if (min_price <= 0 || max_price < min_price || max_orders == 0) {
        PyErr_SetString(PyExc_ValueError, "Invalid min_price, max_price, or max_orders");
        return -1;
    }

    delete self->book;
    delete self->sink;
    self->book = new (std::nothrow) V3BitmapOrderBook(V3Config{
        .min_price = static_cast<Price>(min_price),
        .max_price = static_cast<Price>(max_price),
        .max_orders = static_cast<std::size_t>(max_orders),
    });
    self->sink = new (std::nothrow) VectorTradeSink();
    if (!self->book || !self->sink) {
        delete self->book;
        delete self->sink;
        self->book = nullptr;
        self->sink = nullptr;
        PyErr_NoMemory();
        return -1;
    }
    return 0;
}

PyObject* trades_to_pylist(const std::vector<Trade>& trades) {
    PyObject* list = PyList_New(static_cast<Py_ssize_t>(trades.size()));
    if (!list) {
        return nullptr;
    }
    for (std::size_t i = 0; i < trades.size(); ++i) {
        const Trade& t = trades[i];
        PyObject* tup = Py_BuildValue(
            "(KKKIIKII)",
            static_cast<unsigned long long>(t.seq),
            static_cast<unsigned long long>(t.maker_id),
            static_cast<unsigned long long>(t.taker_id),
            static_cast<unsigned int>(t.maker_trader),
            static_cast<unsigned int>(t.taker_trader),
            static_cast<unsigned long long>(t.price),
            static_cast<unsigned int>(t.qty),
            static_cast<unsigned int>(t.taker_side));
        if (!tup) {
            Py_DECREF(list);
            return nullptr;
        }
        PyList_SET_ITEM(list, static_cast<Py_ssize_t>(i), tup);
    }
    return list;
}

PyObject* PyOrderBook_submit_order(PyObject* raw_self, PyObject* args, PyObject* kwds) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    unsigned long long order_id = 0;
    unsigned int side = 0;
    long long price = 0;
    unsigned int qty = 0;
    unsigned int order_type = 0;
    unsigned int trader_id = 0;
    unsigned int stp = 0;
    unsigned int display_qty = 0;
    unsigned long long timestamp = 0;

    static const char* kwlist[] = {
        "order_id", "side", "price", "qty",
        "order_type", "trader_id", "stp", "display_qty", "timestamp", nullptr
    };

    if (!PyArg_ParseTupleAndKeywords(
            args, kwds, "KILI|IIIIK", const_cast<char**>(kwlist),
            &order_id, &side, &price, &qty,
            &order_type, &trader_id, &stp, &display_qty, &timestamp)) {
        return nullptr;
    }

    self->sink->clear();
    const OrderRequest req{
        .order_id = static_cast<OrderId>(order_id),
        .trader_id = static_cast<TraderId>(trader_id),
        .price = static_cast<Price>(price),
        .qty = static_cast<Qty>(qty),
        .display_qty = static_cast<Qty>(display_qty),
        .side = (side == 0U) ? Side::Buy : Side::Sell,
        .type = static_cast<OrderType>(order_type),
        .stp = static_cast<StpPolicy>(stp),
        .timestamp = static_cast<Timestamp>(timestamp),
    };

    const OrderAck ack = self->book->submit_order(req, *self->sink);
    PyObject* trades = trades_to_pylist(self->sink->trades);
    if (!trades) {
        return nullptr;
    }
    PyObject* res = Py_BuildValue(
        "(IIIIO)",
        static_cast<unsigned int>(ack.status),
        static_cast<unsigned int>(ack.reason),
        static_cast<unsigned int>(ack.filled_qty),
        static_cast<unsigned int>(ack.remaining_qty),
        trades);
    Py_DECREF(trades);
    return res;
}

PyObject* PyOrderBook_cancel_order(PyObject* raw_self, PyObject* args) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    unsigned long long order_id = 0;
    if (!PyArg_ParseTuple(args, "K", &order_id)) {
        return nullptr;
    }
    const OrderAck ack = self->book->cancel_order(static_cast<OrderId>(order_id));
    return Py_BuildValue(
        "(III)",
        static_cast<unsigned int>(ack.status),
        static_cast<unsigned int>(ack.reason),
        static_cast<unsigned int>(ack.remaining_qty));
}

PyObject* PyOrderBook_modify_order(PyObject* raw_self, PyObject* args) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    unsigned long long order_id = 0;
    long long new_price = 0;
    unsigned int new_qty = 0;
    unsigned long long ts = 0;
    if (!PyArg_ParseTuple(args, "KLI|K", &order_id, &new_price, &new_qty, &ts)) {
        return nullptr;
    }
    self->sink->clear();
    const OrderAck ack = self->book->modify_order(
        ModifyRequest{
            .order_id = static_cast<OrderId>(order_id),
            .new_price = static_cast<Price>(new_price),
            .new_qty = static_cast<Qty>(new_qty),
            .timestamp = static_cast<Timestamp>(ts),
        },
        *self->sink);
    PyObject* trades = trades_to_pylist(self->sink->trades);
    if (!trades) {
        return nullptr;
    }
    PyObject* res = Py_BuildValue(
        "(IIIIO)",
        static_cast<unsigned int>(ack.status),
        static_cast<unsigned int>(ack.reason),
        static_cast<unsigned int>(ack.filled_qty),
        static_cast<unsigned int>(ack.remaining_qty),
        trades);
    Py_DECREF(trades);
    return res;
}

PyObject* PyOrderBook_top_of_book(PyObject* raw_self, PyObject* Py_UNUSED(ignored)) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    const TopOfBook tob = self->book->top_of_book();
    return Py_BuildValue(
        "(LKLK)",
        static_cast<long long>(tob.best_bid),
        static_cast<unsigned long long>(tob.best_bid_qty),
        static_cast<long long>(tob.best_ask),
        static_cast<unsigned long long>(tob.best_ask_qty));
}

PyObject* l2_vec_to_pylist(const std::vector<L2Level>& levels) {
    PyObject* list = PyList_New(static_cast<Py_ssize_t>(levels.size()));
    if (!list) {
        return nullptr;
    }
    for (std::size_t i = 0; i < levels.size(); ++i) {
        PyObject* tup = Py_BuildValue(
            "(LKI)",
            static_cast<long long>(levels[i].price),
            static_cast<unsigned long long>(levels[i].visible_qty),
            static_cast<unsigned int>(levels[i].order_count));
        if (!tup) {
            Py_DECREF(list);
            return nullptr;
        }
        PyList_SET_ITEM(list, static_cast<Py_ssize_t>(i), tup);
    }
    return list;
}

PyObject* PyOrderBook_l2_depth(PyObject* raw_self, PyObject* args) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    Py_ssize_t depth = 5;
    if (!PyArg_ParseTuple(args, "|n", &depth) || depth < 0) {
        return nullptr;
    }
    PyObject* bids = l2_vec_to_pylist(self->book->l2_bids(static_cast<std::size_t>(depth)));
    PyObject* asks = l2_vec_to_pylist(self->book->l2_asks(static_cast<std::size_t>(depth)));
    if (!bids || !asks) {
        Py_XDECREF(bids);
        Py_XDECREF(asks);
        return nullptr;
    }
    PyObject* pair = PyTuple_Pack(2, bids, asks);
    Py_DECREF(bids);
    Py_DECREF(asks);
    return pair;
}

PyObject* PyOrderBook_active_order_count(PyObject* raw_self, PyObject* Py_UNUSED(ignored)) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    return PyLong_FromSize_t(self->book->active_order_count());
}

PyObject* PyOrderBook_state_hash(PyObject* raw_self, PyObject* Py_UNUSED(ignored)) {
    auto* self = reinterpret_cast<PyOrderBookObject*>(raw_self);
    return PyLong_FromUnsignedLongLong(self->book->state_hash());
}

PyMethodDef PyOrderBook_methods[] = {
    {"submit_order", reinterpret_cast<PyCFunction>(reinterpret_cast<void(*)(void)>(PyOrderBook_submit_order)), METH_VARARGS | METH_KEYWORDS, "Submit an order"},
    {"cancel_order", PyOrderBook_cancel_order, METH_VARARGS, "Cancel an order"},
    {"modify_order", PyOrderBook_modify_order, METH_VARARGS, "Modify an order"},
    {"top_of_book", PyOrderBook_top_of_book, METH_NOARGS, "Get TopOfBook"},
    {"l2_depth", PyOrderBook_l2_depth, METH_VARARGS, "Get L2 bids and asks"},
    {"active_order_count", PyOrderBook_active_order_count, METH_NOARGS, "Active resting order count"},
    {"state_hash", PyOrderBook_state_hash, METH_NOARGS, "Deterministic L3 state hash"},
    {nullptr, nullptr, 0, nullptr},
};

PyTypeObject PyOrderBookType = {
    PyVarObject_HEAD_INIT(nullptr, 0)
    "lob_py.OrderBook",
    sizeof(PyOrderBookObject),
    0,
    PyOrderBook_dealloc,
    0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    Py_TPFLAGS_DEFAULT,
    "C++20 V3BitmapOrderBook wrapper",
    nullptr, nullptr, nullptr, 0, nullptr, nullptr,
    PyOrderBook_methods,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0,
    PyOrderBook_init,
    nullptr, PyType_GenericNew,
};

PyModuleDef lob_py_module = {
    PyModuleDef_HEAD_INIT,
    "lob_py",
    "Native C++20 V3 Limit Order Book Python extension",
    -1,
    nullptr,
};

} // namespace

PyMODINIT_FUNC PyInit_lob_py(void) {
    if (PyType_Ready(&PyOrderBookType) < 0) {
        return nullptr;
    }
    PyObject* m = PyModule_Create(&lob_py_module);
    if (!m) {
        return nullptr;
    }
    Py_INCREF(&PyOrderBookType);
    if (PyModule_AddObject(m, "OrderBook", reinterpret_cast<PyObject*>(&PyOrderBookType)) < 0) {
        Py_DECREF(&PyOrderBookType);
        Py_DECREF(m);
        return nullptr;
    }
    PyModule_AddIntConstant(m, "BUY", 0);
    PyModule_AddIntConstant(m, "SELL", 1);
    PyModule_AddIntConstant(m, "LIMIT", 0);
    PyModule_AddIntConstant(m, "MARKET", 1);
    PyModule_AddIntConstant(m, "IOC", 2);
    PyModule_AddIntConstant(m, "FOK", 3);
    PyModule_AddIntConstant(m, "POST_ONLY", 4);
    PyModule_AddIntConstant(m, "STP_NONE", 0);
    PyModule_AddIntConstant(m, "STP_CANCEL_NEWEST", 1);
    PyModule_AddIntConstant(m, "STP_CANCEL_OLDEST", 2);
    PyModule_AddIntConstant(m, "STP_DECREMENT", 3);
    PyModule_AddIntConstant(m, "ACK_ACCEPTED", 0);
    PyModule_AddIntConstant(m, "ACK_FILLED", 1);
    PyModule_AddIntConstant(m, "ACK_CANCELLED", 2);
    PyModule_AddIntConstant(m, "ACK_REJECTED", 3);
    PyModule_AddIntConstant(m, "ACK_MODIFIED", 4);
    return m;
}

