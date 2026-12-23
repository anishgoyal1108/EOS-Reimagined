#include "doctest.h"

#include <cstdint>
#include <string>
#include <vector>

#include "common/ids.h"

using namespace eosr;

TEST_CASE("interning returns the same handle for the same string") {
    const std::string s = "0123456789abcdef0123456789abcdef";
    EOS_EpicAccountId a = id_registry::instance().get_epic_account_id(s);
    EOS_EpicAccountId b = id_registry::instance().get_epic_account_id(s);
    CHECK(a == b);
    CHECK(a != nullptr);
    CHECK(a->id_str == s);
    CHECK(a->valid == true);
}

TEST_CASE("epic and product id spaces are independent") {
    const std::string s = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    EOS_ProductUserId a = id_registry::instance().get_product_user_id(s);
    EOS_ProductUserId b = id_registry::instance().get_product_user_id(s);
    CHECK(a == b);
    CHECK(a->valid == true);
    CHECK(id_registry::instance().owns_product_user_id(a));
}

TEST_CASE("opaque id ownership checks never dereference foreign pointers") {
    EOS_EpicAccountId epic = id_registry::instance().get_epic_account_id(
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    CHECK(id_registry::instance().owns_epic_account_id(epic));
    CHECK_FALSE(id_registry::instance().owns_epic_account_id(nullptr));
    CHECK_FALSE(id_registry::instance().owns_product_user_id(nullptr));

    EOS_ProductUserIdDetails foreign;
    foreign.id_str = "cccccccccccccccccccccccccccccccc";
    foreign.valid = true;
    CHECK_FALSE(id_registry::instance().owns_product_user_id(&foreign));
    CHECK_FALSE(id_registry::instance().owns_product_user_id(
        reinterpret_cast<EOS_ProductUserId>(static_cast<std::uintptr_t>(1))));
}

TEST_CASE("batch ProductUserId interning preflights capacity and preserves duplicates") {
    id_registry& ids = id_registry::instance();
    const std::size_t before = ids.product_user_id_count();
    const std::size_t old_limit = ids.set_product_user_id_limit_for_testing(before + 1);
    std::vector<std::string> requested;
    requested.push_back("batch-cap-first-never-used");
    requested.push_back("batch-cap-first-never-used");
    requested.push_back("batch-cap-second-never-used");
    std::vector<EOS_ProductUserId> handles;
    CHECK_FALSE(ids.get_product_user_ids(requested, handles));
    CHECK(handles.empty());
    CHECK(ids.product_user_id_count() == before);

    ids.set_product_user_id_limit_for_testing(before + 2);
    const bool accepted = ids.get_product_user_ids(requested, handles);
    const std::size_t after = ids.product_user_id_count();
    ids.set_product_user_id_limit_for_testing(old_limit);
    REQUIRE(accepted);
    REQUIRE(handles.size() == 3);
    CHECK((handles[0] == handles[1]));
    CHECK((handles[0] != handles[2]));
    CHECK(after == before + 2);
}

TEST_CASE("a batch with one overlong ProductUserId interns none of them") {
    id_registry& ids = id_registry::instance();
    const std::size_t before = ids.product_user_id_count();
    std::vector<std::string> requested;
    requested.push_back("batch-beside-an-overlong-one");
    requested.push_back(std::string(max_interned_id_string_length + 1, 'x'));
    std::vector<EOS_ProductUserId> handles;
    CHECK_FALSE(ids.get_product_user_ids(requested, handles));
    CHECK(handles.empty());
    CHECK(ids.product_user_id_count() == before);
}

TEST_CASE("id validity rules") {
    CHECK(id_string_is_valid("0123456789abcdef0123456789abcdef") == true);
    CHECK(id_string_is_valid("0123456789ABCDEF0123456789ABCDEF") == true);
    CHECK(id_string_is_valid(std::string(id_hex_length, '0')) == false);
    CHECK(id_string_is_valid("tooshort") == false);
    CHECK(id_string_is_valid("0123456789abcdef0123456789abcdeZ") == false);
}

TEST_CASE("opaque id interning rejects overlong input") {
    const std::string at_limit(max_interned_id_string_length, 'x');
    const std::string over_limit(max_interned_id_string_length + 1, 'x');

    CHECK(id_registry::instance().get_product_user_id(at_limit) != nullptr);
    CHECK(id_registry::instance().get_epic_account_id(at_limit) != nullptr);
    CHECK(id_registry::instance().get_product_user_id(over_limit) == nullptr);
    CHECK(id_registry::instance().get_epic_account_id(over_limit) == nullptr);
}
