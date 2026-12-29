/**
 * @file gateway_identity_test.cpp
 * @brief CTP 网关实例身份与命名校验纯函数单测（《帧契约：general》§5；issue #1280）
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
                     GatewayInterface interface,
                     GatewayNameErrorKind expected_kind,
                     std::string_view expected_fragment) {
    SCOPED_TRACE(std::string(name));
    const auto err = GatewayIdentity::validate_name(name, interface);
    ASSERT_TRUE(err.has_value());
    EXPECT_EQ(kind_code(err->kind), kind_code(expected_kind));
    EXPECT_FALSE(err->message.empty());
    EXPECT_NE(err->message.find(expected_fragment), std::string::npos) << err->message;

    // derive 对同一个非法名字同样拒绝，不得静默截断/回退成旧名字。
    GatewayNameError derive_error;
    const auto derived = GatewayIdentity::derive(name, kHome, interface, derive_error);
    EXPECT_FALSE(derived.has_value());
    EXPECT_EQ(kind_code(derive_error.kind), kind_code(expected_kind));
    EXPECT_NE(derive_error.message.find(expected_fragment), std::string::npos)
        << derive_error.message;
}

TEST(GatewayIdentityTest, ValidNamesDeriveIdentityAndPaths) {
    struct ValidCase {
        std::string name;
        GatewayInterface interface;
    };
    const std::vector<ValidCase> valid_cases = {
        {"dzmd_ctp_02", GatewayInterface::Md}, {"dztd_ctp_v769", GatewayInterface::Td},
        {"dzmd_ctp", GatewayInterface::Md},    {"dztd_ctp_tts", GatewayInterface::Td},
        {"dztd_ctp", GatewayInterface::Td},
    };
    for (const auto& test_case : valid_cases) {
        const auto& expected_name = test_case.name;
        SCOPED_TRACE(expected_name);
        EXPECT_FALSE(
            GatewayIdentity::validate_name(expected_name, test_case.interface).has_value());

        GatewayNameError error;
        const auto derived =
            GatewayIdentity::derive(expected_name, kHome, test_case.interface, error);
        ASSERT_TRUE(derived.has_value());
        EXPECT_TRUE(error.message.empty());

        const auto& identity = *derived;
        EXPECT_EQ(static_cast<int>(identity.interface()), static_cast<int>(test_case.interface));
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
    const auto first = GatewayIdentity::derive("dzmd_ctp_02", kHome, GatewayInterface::Md, error);
    const auto second = GatewayIdentity::derive("dzmd_ctp_03", kHome, GatewayInterface::Md, error);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(first->name(), second->name());
    EXPECT_NE(first->config_path(), second->config_path());
    EXPECT_NE(first->flow_dir(), second->flow_dir());
}

TEST(GatewayIdentityTest, BoundaryLength63IsAccepted) {
    const std::string name63 = "dzmd_ctp_" + repeat_char(54, 'a');
    ASSERT_EQ(name63.size(), 63u);
    EXPECT_FALSE(GatewayIdentity::validate_name(name63, GatewayInterface::Md).has_value());

    GatewayNameError error;
    const auto derived = GatewayIdentity::derive(name63, kHome, GatewayInterface::Md, error);
    ASSERT_TRUE(derived.has_value());
    EXPECT_EQ(derived->name(), name63);

    const std::string td_name63 = "dztd_ctp_" + repeat_char(54, 'b');
    ASSERT_EQ(td_name63.size(), 63u);
    EXPECT_FALSE(GatewayIdentity::validate_name(td_name63, GatewayInterface::Td).has_value());
}

TEST(GatewayIdentityTest, FullSuffixCharsetIsAccepted) {
    struct ValidCase {
        std::string name;
        GatewayInterface interface;
    };
    for (const auto& test_case : {ValidCase{"dzmd_ctp_02", GatewayInterface::Md},
                                  ValidCase{"dzmd_ctp_AA-09_zz", GatewayInterface::Md},
                                  ValidCase{"dztd_ctp_V769-a_b", GatewayInterface::Td}}) {
        SCOPED_TRACE(test_case.name);
        EXPECT_FALSE(
            GatewayIdentity::validate_name(test_case.name, test_case.interface).has_value());
    }
}

TEST(GatewayIdentityTest, EmptyNameIsRejected) {
    expect_rejected("", GatewayInterface::Md, GatewayNameErrorKind::EmptyName, "empty");
}

TEST(GatewayIdentityTest, InvalidPrefixIsRejected) {
    for (const char* name : {"foo_ctp_02", "dzmc_ctp_02", "DZMD_CTP_02", "dztraderd",
                             " dzmd_ctp_02", "../dzmd_ctp_02"}) {
        expect_rejected(name, GatewayInterface::Md, GatewayNameErrorKind::InvalidPrefix, "prefix");
    }
}

TEST(GatewayIdentityTest, MismatchedGatewayPrefixIsRejected) {
    expect_rejected("dztd_ctp_v769", GatewayInterface::Md, GatewayNameErrorKind::InvalidPrefix,
                    "prefix");
    expect_rejected("dztd_ctp_tts", GatewayInterface::Md, GatewayNameErrorKind::InvalidPrefix,
                    "prefix");
    expect_rejected("dzmd_ctp_02", GatewayInterface::Td, GatewayNameErrorKind::InvalidPrefix,
                    "prefix");
    expect_rejected("dzmd_ctp", GatewayInterface::Td, GatewayNameErrorKind::InvalidPrefix,
                    "prefix");

    const auto md_err = GatewayIdentity::validate_name("dztd_ctp_v769", GatewayInterface::Md);
    ASSERT_TRUE(md_err.has_value());
    EXPECT_NE(md_err->message.find("dzmd_"), std::string::npos) << md_err->message;
    const auto td_err = GatewayIdentity::validate_name("dzmd_ctp_02", GatewayInterface::Td);
    ASSERT_TRUE(td_err.has_value());
    EXPECT_NE(td_err->message.find("dztd_"), std::string::npos) << td_err->message;
}

TEST(GatewayIdentityTest, WrongInterfaceSegmentIsRejected) {
    expect_rejected("dztd_v769_ctp", GatewayInterface::Td,
                    GatewayNameErrorKind::InvalidInterfaceSegment, "ctp");
    expect_rejected("dztd_", GatewayInterface::Td, GatewayNameErrorKind::InvalidInterfaceSegment,
                    "ctp");
    expect_rejected("dzmd_02_ctp", GatewayInterface::Md,
                    GatewayNameErrorKind::InvalidInterfaceSegment, "ctp");
    expect_rejected("dzmd_ctpfoo", GatewayInterface::Md,
                    GatewayNameErrorKind::InvalidInterfaceSegment, "ctp");
    expect_rejected("dzmd_", GatewayInterface::Md, GatewayNameErrorKind::InvalidInterfaceSegment,
                    "ctp");
}

TEST(GatewayIdentityTest, EmptySuffixIsRejected) {
    expect_rejected("dzmd_ctp_", GatewayInterface::Md, GatewayNameErrorKind::EmptySuffix, "suffix");
    expect_rejected("dztd_ctp_", GatewayInterface::Td, GatewayNameErrorKind::EmptySuffix, "suffix");
}

TEST(GatewayIdentityTest, DotInNameIsRejectedNotTruncated) {
    expect_rejected("dztd_ctp_v7.6.9", GatewayInterface::Td,
                    GatewayNameErrorKind::InvalidSuffixCharacter, "character");
    for (const char* name : {"dzmd_ctp_02.old", "dzmd_ctp_.02"}) {
        expect_rejected(name, GatewayInterface::Md, GatewayNameErrorKind::InvalidSuffixCharacter,
                        "character");
    }
}

TEST(GatewayIdentityTest, WhitespaceAndPathSeparatorsAreRejected) {
    for (const char* name : {"dzmd_ctp_02 ", "dzmd_ctp_ 02", "dzmd_ctp_0\t2", "dzmd_ctp_0\n2",
                             "dzmd_ctp_0/2", "dzmd_ctp_0\\2", "dzmd_ctp_02/../other"}) {
        expect_rejected(name, GatewayInterface::Md, GatewayNameErrorKind::InvalidSuffixCharacter,
                        "character");
    }
}

TEST(GatewayIdentityTest, OtherInvalidSuffixCharactersAreRejected) {
    for (const char* name : {"dzmd_ctp_0@2", "dzmd_ctp_0+2", "dzmd_ctp_0:2", "dzmd_ctp_0%2"}) {
        expect_rejected(name, GatewayInterface::Md, GatewayNameErrorKind::InvalidSuffixCharacter,
                        "character");
    }
}

TEST(GatewayIdentityTest, OverLength63BytesIsRejected) {
    const std::string name64 = "dzmd_ctp_" + repeat_char(55, 'a');
    ASSERT_EQ(name64.size(), 64u);
    expect_rejected(name64, GatewayInterface::Md, GatewayNameErrorKind::TooLong, "63");

    const std::string name200 = "dztd_ctp_" + repeat_char(191, 'b');
    ASSERT_EQ(name200.size(), 200u);
    expect_rejected(name200, GatewayInterface::Td, GatewayNameErrorKind::TooLong, "63");
}

}  // namespace
}  // namespace dztrader::ctp
