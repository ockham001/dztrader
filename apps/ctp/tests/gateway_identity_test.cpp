/**
 * @file gateway_identity_test.cpp
 * @brief 网关实例身份与命名校验纯函数单测（《帧契约：general》§5；issue #1280）
 *
 * 期望值全部来自命名契约与 spec #1279 / #1280 的独立输入推导，不调用被测函数反算。
 */

#include "common/gateway_identity.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::ctp {
namespace {

const std::filesystem::path kHome("dz_home_1280");

std::string repeat_char(std::size_t count, char c) { return std::string(count, c); }

int kind_code(GatewayNameErrorKind kind) { return static_cast<int>(kind); }

void expect_rejected(std::string_view name,
                     GatewayNameErrorKind expected_kind,
                     std::string_view expected_fragment) {
    SCOPED_TRACE(std::string(name));
    const auto err = GatewayIdentity::validate_name(name);
    ASSERT_TRUE(err.has_value());
    EXPECT_EQ(kind_code(err->kind), kind_code(expected_kind));
    EXPECT_FALSE(err->message.empty());
    EXPECT_NE(err->message.find(expected_fragment), std::string::npos) << err->message;

    // derive 对同一个非法名字同样拒绝，不得静默截断/回退成旧名字。
    GatewayNameError derive_error;
    const auto derived = GatewayIdentity::derive(name, kHome, derive_error);
    EXPECT_FALSE(derived.has_value());
    EXPECT_EQ(kind_code(derive_error.kind), kind_code(expected_kind));
    EXPECT_NE(derive_error.message.find(expected_fragment), std::string::npos)
        << derive_error.message;
}

TEST(GatewayIdentityTest, ValidNamesDeriveIdentityAndPaths) {
    const std::vector<std::string> valid_names = {
        "dzmd_ctp_02",
        "dztd_ctp_v769",
        "dzmd_ctp",
        "dztd_ctp_tts",
    };
    for (const auto& expected_name : valid_names) {
        SCOPED_TRACE(expected_name);
        EXPECT_FALSE(GatewayIdentity::validate_name(expected_name).has_value());

        GatewayNameError error;
        const auto derived = GatewayIdentity::derive(expected_name, kHome, error);
        ASSERT_TRUE(derived.has_value());
        EXPECT_TRUE(error.message.empty());

        const auto& identity = *derived;
        EXPECT_EQ(identity.name(), expected_name);
        EXPECT_EQ(identity.logger_name(), expected_name);
        EXPECT_EQ(identity.reader_name(), expected_name);
        EXPECT_EQ(identity.semaphore_name(), expected_name);
        EXPECT_EQ(identity.md_channel_name(), expected_name);

        // 契约布局：$DZTRADER_HOME/configs/<name>.json 与 $DZTRADER_HOME/flow/<name>
        const std::filesystem::path expected_cfg = kHome / "configs" / (expected_name + ".json");
        const std::filesystem::path expected_flow = kHome / "flow" / expected_name;
        EXPECT_EQ(identity.config_path(), expected_cfg);
        EXPECT_EQ(identity.flow_dir(), expected_flow);
        EXPECT_EQ(identity.config_path().filename().string(), expected_name + ".json");
        EXPECT_EQ(identity.config_path().parent_path().filename().string(), "configs");
        EXPECT_EQ(identity.flow_dir().filename().string(), expected_name);
        EXPECT_EQ(identity.flow_dir().parent_path().filename().string(), "flow");
    }
}

TEST(GatewayIdentityTest, DifferentInstancesDeriveDifferentPaths) {
    GatewayNameError error;
    const auto first = GatewayIdentity::derive("dzmd_ctp_02", kHome, error);
    const auto second = GatewayIdentity::derive("dzmd_ctp_03", kHome, error);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(first->name(), second->name());
    EXPECT_NE(first->config_path(), second->config_path());
    EXPECT_NE(first->flow_dir(), second->flow_dir());
}

TEST(GatewayIdentityTest, BoundaryLength63IsAccepted) {
    const std::string name63 = "dzmd_ctp_" + repeat_char(54, 'a');
    ASSERT_EQ(name63.size(), 63u);
    EXPECT_FALSE(GatewayIdentity::validate_name(name63).has_value());

    GatewayNameError error;
    const auto derived = GatewayIdentity::derive(name63, kHome, error);
    ASSERT_TRUE(derived.has_value());
    EXPECT_EQ(derived->name(), name63);

    const std::string td_name63 = "dztd_ctp_" + repeat_char(54, 'b');
    ASSERT_EQ(td_name63.size(), 63u);
    EXPECT_FALSE(GatewayIdentity::validate_name(td_name63).has_value());
}

TEST(GatewayIdentityTest, FullSuffixCharsetIsAccepted) {
    for (const char* name : {"dzmd_ctp_02", "dzmd_ctp_AA-09_zz", "dztd_ctp_V769-a_b"}) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(GatewayIdentity::validate_name(name).has_value());
    }
}

TEST(GatewayIdentityTest, EmptyNameIsRejected) {
    expect_rejected("", GatewayNameErrorKind::EmptyName, "empty");
}

TEST(GatewayIdentityTest, InvalidPrefixIsRejected) {
    for (const char* name : {"foo_ctp_02", "dzmc_ctp_02", "DZMD_CTP_02", "dztraderd",
                             " dzmd_ctp_02", "../dzmd_ctp_02"}) {
        expect_rejected(name, GatewayNameErrorKind::InvalidPrefix, "prefix");
    }
}

TEST(GatewayIdentityTest, WrongInterfaceSegmentIsRejected) {
    for (const char* name : {"dztd_v769_ctp", "dzmd_02_ctp", "dzmd_ctpfoo", "dzmd_", "dztd_"}) {
        expect_rejected(name, GatewayNameErrorKind::InvalidInterfaceSegment, "ctp");
    }
}

TEST(GatewayIdentityTest, EmptySuffixIsRejected) {
    for (const char* name : {"dzmd_ctp_", "dztd_ctp_"}) {
        expect_rejected(name, GatewayNameErrorKind::EmptySuffix, "suffix");
    }
}

TEST(GatewayIdentityTest, DotInNameIsRejectedNotTruncated) {
    for (const char* name : {"dztd_ctp_v7.6.9", "dzmd_ctp_02.old", "dzmd_ctp_.02"}) {
        expect_rejected(name, GatewayNameErrorKind::InvalidSuffixCharacter, "character");
    }
}

TEST(GatewayIdentityTest, WhitespaceAndPathSeparatorsAreRejected) {
    for (const char* name : {"dzmd_ctp_02 ", "dzmd_ctp_ 02", "dzmd_ctp_0\t2", "dzmd_ctp_0\n2",
                             "dzmd_ctp_0/2", "dzmd_ctp_0\\2", "dzmd_ctp_02/../other"}) {
        expect_rejected(name, GatewayNameErrorKind::InvalidSuffixCharacter, "character");
    }
}

TEST(GatewayIdentityTest, OtherInvalidSuffixCharactersAreRejected) {
    for (const char* name : {"dzmd_ctp_0@2", "dzmd_ctp_0+2", "dzmd_ctp_0:2", "dzmd_ctp_0%2"}) {
        expect_rejected(name, GatewayNameErrorKind::InvalidSuffixCharacter, "character");
    }
}

TEST(GatewayIdentityTest, OverLength63BytesIsRejected) {
    const std::string name64 = "dzmd_ctp_" + repeat_char(55, 'a');
    ASSERT_EQ(name64.size(), 64u);
    expect_rejected(name64, GatewayNameErrorKind::TooLong, "63");

    const std::string name200 = "dztd_ctp_" + repeat_char(191, 'b');
    ASSERT_EQ(name200.size(), 200u);
    expect_rejected(name200, GatewayNameErrorKind::TooLong, "63");
}

}  // namespace
}  // namespace dztrader::ctp
