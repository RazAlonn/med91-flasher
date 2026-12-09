#include "result.hpp"

#include <doctest/doctest.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace {

template <class T>
concept CanFormResult = requires { typename med9::Result<T>; };

template <class R>
concept HasDeref = requires(R r) { *r; };

template <class R>
concept HasArrow = requires(R r) { r.operator->(); };

// Compile-time Result<T> contract assertions.
static_assert(CanFormResult<int>);
static_assert(CanFormResult<med9::Unit>);
static_assert(!CanFormResult<bool>);
static_assert(!CanFormResult<const bool>);
static_assert(!CanFormResult<med9::Error>);
static_assert(!std::is_convertible_v<med9::Result<int>, bool>);
static_assert(!std::is_constructible_v<bool, med9::Result<int>>);
static_assert(!HasDeref<med9::Result<int>>);
static_assert(!HasArrow<med9::Result<std::string>>);
static_assert(std::is_copy_constructible_v<med9::Result<int>>);
static_assert(std::is_copy_assignable_v<med9::Result<int>>);
static_assert(std::is_nothrow_move_assignable_v<med9::Result<int>>);
static_assert(std::is_move_constructible_v<med9::Result<std::unique_ptr<int>>>);
static_assert(std::is_move_assignable_v<med9::Result<std::unique_ptr<int>>>);
static_assert(!std::is_copy_constructible_v<med9::Result<std::unique_ptr<int>>>);
static_assert(!std::is_copy_assignable_v<med9::Result<std::unique_ptr<int>>>);

struct ThrowingPayload {
    int id = 0;
    bool throw_on_copy = false;
    bool throw_on_move = false;

    ThrowingPayload(int v, bool copy_throws, bool move_throws) noexcept
        : id(v), throw_on_copy(copy_throws), throw_on_move(move_throws) {}

    ThrowingPayload(const ThrowingPayload& other)
        : id(other.id), throw_on_copy(other.throw_on_copy), throw_on_move(other.throw_on_move) {
        if (other.throw_on_copy) {
            throw std::runtime_error("copy boom");
        }
    }

    ThrowingPayload(ThrowingPayload&& other)
        : id(other.id), throw_on_copy(other.throw_on_copy), throw_on_move(other.throw_on_move) {
        if (other.throw_on_move) {
            throw std::runtime_error("move boom");
        }
    }

    ThrowingPayload& operator=(const ThrowingPayload&) = default;
    ThrowingPayload& operator=(ThrowingPayload&&) = default;
    ~ThrowingPayload() = default;
};

struct ThrowingCopyNothrowMove {
    int id = 0;
    bool throw_on_copy = false;

    ThrowingCopyNothrowMove(int v, bool copy_throws) noexcept
        : id(v), throw_on_copy(copy_throws) {}

    ThrowingCopyNothrowMove(const ThrowingCopyNothrowMove& other)
        : id(other.id), throw_on_copy(other.throw_on_copy) {
        if (other.throw_on_copy) {
            throw std::runtime_error("copy boom");
        }
    }

    ThrowingCopyNothrowMove(ThrowingCopyNothrowMove&& other) noexcept
        : id(other.id), throw_on_copy(other.throw_on_copy) {}

    ThrowingCopyNothrowMove& operator=(const ThrowingCopyNothrowMove&) = default;
    ThrowingCopyNothrowMove& operator=(ThrowingCopyNothrowMove&&) noexcept = default;
    ~ThrowingCopyNothrowMove() = default;
};

static_assert(!std::is_nothrow_move_constructible_v<ThrowingPayload>);
static_assert(std::is_nothrow_move_constructible_v<ThrowingCopyNothrowMove>);

// .value() && returns by value so temporaries cannot dangle.
static_assert(std::is_same_v<decltype(med9::Result<std::string>{std::string{"ok"}}.value()), std::string>);
static_assert(std::is_same_v<decltype(std::declval<med9::Result<int>&>().value()), int&>);
static_assert(std::is_same_v<decltype(std::declval<const med9::Result<int>&>().value()), const int&>);

med9::Result<int> add_via_try(med9::Result<int> a, med9::Result<int> b) {
    MED9_TRY(lhs, std::move(a));
    MED9_TRY(rhs, std::move(b));
    return lhs + rhs;
}

med9::Result<std::unique_ptr<int>> make_unique_via_try(bool succeed) {
    auto step = [&]() -> med9::Result<std::unique_ptr<int>> {
        if (!succeed) {
            return med9::Error::protocol("missing value");
        }
        return std::make_unique<int>(77);
    };
    MED9_TRY(ptr, step());
    return ptr;
}

med9::Done run_done_step(bool succeed) {
    auto step = [&]() -> med9::Done {
        if (!succeed) {
            return med9::Error::link("channel dropped");
        }
        return med9::ok();
    };
    MED9_TRY_DONE(step());
    return med9::ok();
}

} // namespace

TEST_CASE("Result holds value and returns by value from rvalue") {
    med9::Result<std::string> res{std::string{"1K8907115F"}};
    REQUIRE(res.ok());
    CHECK(res.value() == "1K8907115F");

    const std::string moved = med9::Result<std::string>{std::string{"temporary"}}.value();
    CHECK(moved == "temporary");
}

TEST_CASE("Result holds structured Error") {
    med9::Result<int> res = med9::Error::device_open("OpenPort not found");
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::DeviceOpen);
    CHECK(res.error().message == "OpenPort not found");
    CHECK(std::string{med9::error_kind_name(res.error().kind)} == "DeviceOpen");
}

TEST_CASE("MED9_TRY propagates values, errors, and move-only types") {
    const auto sum = add_via_try(med9::Result<int>{19}, med9::Result<int>{23});
    REQUIRE(sum.ok());
    CHECK(sum.value() == 42);

    const auto err_first = add_via_try(med9::Error::timeout("first"), med9::Result<int>{23});
    REQUIRE(!err_first.ok());
    CHECK(err_first.error().kind == med9::ErrorKind::Timeout);
    CHECK(err_first.error().message == "first");

    const auto err_second = add_via_try(med9::Result<int>{19}, med9::Error::invalid_input("second"));
    REQUIRE(!err_second.ok());
    CHECK(err_second.error().kind == med9::ErrorKind::InvalidInput);
    CHECK(err_second.error().message == "second");

    auto move_ok = make_unique_via_try(true);
    REQUIRE(move_ok.ok());
    REQUIRE(move_ok.value() != nullptr);
    CHECK(*move_ok.value() == 77);

    const auto move_err = make_unique_via_try(false);
    REQUIRE(!move_err.ok());
    CHECK(move_err.error().kind == med9::ErrorKind::Protocol);
}

TEST_CASE("Done and MED9_TRY_DONE handle unit results") {
    const auto ok_res = run_done_step(true);
    CHECK(ok_res.ok());
    CHECK(ok_res.value() == med9::Unit{});

    const auto err_res = run_done_step(false);
    REQUIRE(!err_res.ok());
    CHECK(err_res.error().kind == med9::ErrorKind::Link);
}

TEST_CASE("Result assignment never enters valueless_by_exception when T throws") {
    // Move assignment from a throwing-move payload into an Error restores the original Error.
    med9::Result<ThrowingPayload> dst_err = med9::Error::timeout("original error");
    med9::Result<ThrowingPayload> src_move{ThrowingPayload{10, false, false}};
    src_move.value().throw_on_move = true;

    bool threw = false;
    try {
        dst_err = std::move(src_move);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    REQUIRE(threw);
    REQUIRE(!dst_err.ok());
    CHECK(dst_err.error().kind == med9::ErrorKind::Timeout);
    CHECK(dst_err.error().message == "original error");

    // MED9_TRY propagates the recovered Error cleanly without std::bad_variant_access.
    auto propagate = [&]() -> med9::Result<int> {
        MED9_TRY(p, std::move(dst_err));
        return p.id;
    };
    const auto propagated = propagate();
    REQUIRE(!propagated.ok());
    CHECK(propagated.error().kind == med9::ErrorKind::Timeout);
    CHECK(propagated.error().message == "original error");

    // Move assignment from a throwing-move payload into an existing value falls back to Internal Error.
    med9::Result<ThrowingPayload> dst_val{ThrowingPayload{1, false, false}};
    med9::Result<ThrowingPayload> src_move2{ThrowingPayload{2, false, false}};
    src_move2.value().throw_on_move = true;

    threw = false;
    try {
        dst_val = std::move(src_move2);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    REQUIRE(threw);
    REQUIRE(!dst_val.ok());
    CHECK(dst_val.error().kind == med9::ErrorKind::Internal);

    // Copy assignment from a throwing-copy/throwing-move payload into an Error restores the original Error.
    med9::Result<ThrowingPayload> dst_copy_err = med9::Error::link("keep me");
    const med9::Result<ThrowingPayload> src_copy{ThrowingPayload{3, true, false}};
    threw = false;
    try {
        dst_copy_err = src_copy;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    REQUIRE(threw);
    REQUIRE(!dst_copy_err.ok());
    CHECK(dst_copy_err.error().kind == med9::ErrorKind::Link);
    CHECK(dst_copy_err.error().message == "keep me");

    // Copy assignment for nothrow-movable T preserves existing value on copy failure (strong guarantee).
    med9::Result<ThrowingCopyNothrowMove> dst_strong{ThrowingCopyNothrowMove{42, false}};
    const med9::Result<ThrowingCopyNothrowMove> src_strong{ThrowingCopyNothrowMove{99, true}};
    threw = false;
    try {
        dst_strong = src_strong;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    REQUIRE(threw);
    REQUIRE(dst_strong.ok());
    CHECK(dst_strong.value().id == 42);
}
