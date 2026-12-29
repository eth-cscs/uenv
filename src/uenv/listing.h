// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <concepts>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <uenv/name.h>
#include <uenv/record_db.h>
#include <uenv/record_print.h>
#include <util/expected.h>

namespace uenv {

// The images that a registry has: the answer to a search, the image of a
// label, and the names for tab completion. The commands that read or change a
// registry use a listing, and do not know how it works. Only records cross
// the interface.
//
// An implementation is any type with the five functions of
// listing_implementation. It does not derive from a base class. An
// implementation that does not need a write gives success and does nothing.

// The type of the result of each function that can fail.
template <typename T> using listing_result = util::expected<T, std::string>;

template <typename T>
concept listing_implementation =
    std::move_constructible<T> &&
    requires(T& t, const record_query& q, const uenv::name& n,
             const object_record& r) {
        // read: the records that match q
        {
            t.find(q)
        } -> std::same_as<listing_result<std::vector<object_record>>>;
        // read: get the changes of the registry
        { t.refresh() } -> std::same_as<listing_result<void>>;
        // write, before an image with the name n is pushed or copied: make
        // the listing ready for it. An error stops the push or the copy.
        { t.prepare(n) } -> std::same_as<listing_result<void>>;
        // write, after an image was pushed or copied
        { t.added(r) } -> std::same_as<listing_result<void>>;
        // write, after an image was deleted
        { t.deleted(r) } -> std::same_as<listing_result<void>>;
    };

// A listing holds one implementation, and owns it. It can be moved, and not
// copied: an implementation has state, for example a local copy of what the
// registry has, which two copies would change differently. A listing that was
// moved from can only be assigned to or destroyed.
class listing {
  public:
    template <typename T>
    requires(!std::same_as<std::remove_cvref_t<T>, listing> &&
             listing_implementation<std::remove_cvref_t<T>> &&
             std::constructible_from<std::remove_cvref_t<T>, T>)
    listing(T&& impl)
        : self_(std::make_unique<model<std::remove_cvref_t<T>>>(
              std::forward<T>(impl))) {
    }

    listing(listing&&) noexcept = default;
    listing& operator=(listing&&) noexcept = default;
    listing(const listing&) = delete;
    listing& operator=(const listing&) = delete;

    listing_result<std::vector<object_record>> find(const record_query& q) {
        return self_->find(q);
    }
    listing_result<void> refresh() {
        return self_->refresh();
    }
    listing_result<void> prepare(const uenv::name& n) {
        return self_->prepare(n);
    }
    listing_result<void> added(const object_record& r) {
        return self_->added(r);
    }
    listing_result<void> deleted(const object_record& r) {
        return self_->deleted(r);
    }

  private:
    struct concept_t {
        virtual ~concept_t() = default;
        virtual listing_result<std::vector<object_record>>
        find(const record_query&) = 0;
        virtual listing_result<void> refresh() = 0;
        virtual listing_result<void> prepare(const uenv::name&) = 0;
        virtual listing_result<void> added(const object_record&) = 0;
        virtual listing_result<void> deleted(const object_record&) = 0;
    };

    template <typename T> struct model final : concept_t {
        template <typename U> explicit model(U&& u) : impl(std::forward<U>(u)) {
        }
        listing_result<std::vector<object_record>>
        find(const record_query& q) override {
            return impl.find(q);
        }
        listing_result<void> refresh() override {
            return impl.refresh();
        }
        listing_result<void> prepare(const uenv::name& n) override {
            return impl.prepare(n);
        }
        listing_result<void> added(const object_record& r) override {
            return impl.added(r);
        }
        listing_result<void> deleted(const object_record& r) override {
            return impl.deleted(r);
        }
        T impl;
    };

    std::unique_ptr<concept_t> self_;
};

} // namespace uenv
