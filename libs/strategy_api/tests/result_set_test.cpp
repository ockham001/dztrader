#include <gtest/gtest.h>

#include <climits>
#include <cfloat>

#include <dztrader/api.h>
#include <dztrader/error_code.h>
#include "result_set.h"
#include "vector_result_set.h"

using namespace dztrader::strategy_api_internal;

namespace {

dztrader::ResultSet* make_test_rs() {
    std::vector<ColumnMeta> cols = {
        {dztrader::ColumnType::Int64, "order_id"},
        {dztrader::ColumnType::Float64, "price"},
        {dztrader::ColumnType::String, "instrument_id"},
        {dztrader::ColumnType::Bool, "is_active"},
    };
    std::vector<Row> rows = {
        {int64_t(1001), 3500.5, std::string("au2506"), true},
        {int64_t(1002), 3510.0, std::string("au2507"), false},
        {ColumnValue(std::monostate{}), DBL_MAX, std::string("rb2506"), true},
    };
    auto impl = std::make_unique<VectorResultSet>(std::move(cols), std::move(rows));
    return new dztrader::ResultSet{std::move(impl)};
}

dztrader::ResultSet* make_empty_rs() {
    std::vector<ColumnMeta> cols = {
        {dztrader::ColumnType::Int64, "id"},
    };
    auto impl = std::make_unique<VectorResultSet>(std::move(cols), std::vector<Row>{});
    return new dztrader::ResultSet{std::move(impl)};
}

dztrader::ResultSet* make_error_rs() {
    std::vector<ColumnMeta> cols;
    auto impl = std::make_unique<VectorResultSet>(
        std::move(cols), std::vector<Row>{}, static_cast<int32_t>(dztrader::ErrorCode::NotFound));
    return new dztrader::ResultSet{std::move(impl)};
}

}  // namespace

TEST(ResultSetTest, BasicIteration) {
    auto* rs = make_test_rs();
    ASSERT_NE(rs, nullptr);

    EXPECT_TRUE(rs->impl->next());
    EXPECT_EQ(rs->impl->get_int64(0), 1001);
    EXPECT_DOUBLE_EQ(rs->impl->get_float64(1), 3500.5);
    EXPECT_STREQ(rs->impl->get_string(2), "au2506");
    EXPECT_TRUE(rs->impl->get_bool(3));

    EXPECT_TRUE(rs->impl->next());
    EXPECT_EQ(rs->impl->get_int64(0), 1002);
    EXPECT_DOUBLE_EQ(rs->impl->get_float64(1), 3510.0);
    EXPECT_STREQ(rs->impl->get_string(2), "au2507");
    EXPECT_FALSE(rs->impl->get_bool(3));

    EXPECT_TRUE(rs->impl->next());
    EXPECT_TRUE(rs->impl->is_null(0));
    EXPECT_EQ(rs->impl->get_int64(0), INT64_MAX);
    EXPECT_DOUBLE_EQ(rs->impl->get_float64(1), DBL_MAX);
    EXPECT_STREQ(rs->impl->get_string(2), "rb2506");

    EXPECT_FALSE(rs->impl->next());
    EXPECT_FALSE(rs->impl->next());

    delete rs;
}

TEST(ResultSetTest, ColumnMeta) {
    auto* rs = make_test_rs();
    EXPECT_EQ(rs->impl->column_count(), 4u);
    EXPECT_EQ(rs->impl->column_type(0), dztrader::ColumnType::Int64);
    EXPECT_EQ(rs->impl->column_type(1), dztrader::ColumnType::Float64);
    EXPECT_EQ(rs->impl->column_type(2), dztrader::ColumnType::String);
    EXPECT_EQ(rs->impl->column_type(3), dztrader::ColumnType::Bool);
    EXPECT_STREQ(rs->impl->column_name(0), "order_id");
    EXPECT_STREQ(rs->impl->column_name(1), "price");
    EXPECT_STREQ(rs->impl->column_name(2), "instrument_id");
    EXPECT_STREQ(rs->impl->column_name(3), "is_active");
    delete rs;
}

TEST(ResultSetTest, Status) {
    auto* ok_rs = make_test_rs();
    EXPECT_EQ(ok_rs->impl->status(), 0);
    delete ok_rs;

    auto* err_rs = make_error_rs();
    EXPECT_EQ(err_rs->impl->status(), static_cast<int32_t>(dztrader::ErrorCode::NotFound));
    delete err_rs;
}

TEST(ResultSetTest, NullHandling) {
    auto* rs = make_test_rs();
    rs->impl->next();
    rs->impl->next();
    rs->impl->next();

    EXPECT_TRUE(rs->impl->is_null(0));
    EXPECT_EQ(rs->impl->get_int64(0), INT64_MAX);

    EXPECT_FALSE(rs->impl->is_null(1));
    EXPECT_DOUBLE_EQ(rs->impl->get_float64(1), DBL_MAX);

    delete rs;
}

TEST(ResultSetTest, EmptyResultSet) {
    auto* rs = make_empty_rs();
    EXPECT_EQ(rs->impl->column_count(), 1u);
    EXPECT_FALSE(rs->impl->next());
    EXPECT_EQ(rs->impl->status(), 0);
    delete rs;
}

TEST(ResultSetTest, IndexOutOfBounds) {
    auto* rs = make_test_rs();
    rs->impl->next();

    EXPECT_EQ(rs->impl->column_type(99), dztrader::ColumnType::Null);
    EXPECT_STREQ(rs->impl->column_name(99), "");
    EXPECT_TRUE(rs->impl->is_null(99));
    EXPECT_EQ(rs->impl->get_int64(99), INT64_MAX);
    EXPECT_DOUBLE_EQ(rs->impl->get_float64(99), DBL_MAX);
    EXPECT_STREQ(rs->impl->get_string(99), "");
    EXPECT_FALSE(rs->impl->get_bool(99));

    delete rs;
}

TEST(ResultSetTest, TypeMismatch) {
    auto* rs = make_test_rs();
    rs->impl->next();

    EXPECT_DOUBLE_EQ(rs->impl->get_float64(0), DBL_MAX);
    EXPECT_EQ(rs->impl->get_int64(1), INT64_MAX);
    EXPECT_STREQ(rs->impl->get_string(0), "");
    EXPECT_FALSE(rs->impl->get_bool(0));

    delete rs;
}

TEST(ResultSetTest, CloseIsSafe) {
    auto* rs = make_test_rs();
    ASSERT_NE(rs, nullptr);
    ASSERT_TRUE(dz_resultset_next(rs));  // 先经公开 API 使用, 再走公开 API 释放
    EXPECT_STREQ(dz_resultset_column_name(rs, 0), "order_id");
    dz_resultset_close(rs);
    dz_resultset_close(nullptr);  // NULL 安全 no-op

    // close(NULL) 之后空句柄语义保持: 各 getter 走契约缺省值
    EXPECT_FALSE(dz_resultset_next(nullptr));
    EXPECT_EQ(dz_resultset_status(nullptr), static_cast<int32_t>(dztrader::ErrorCode::Internal));
    EXPECT_EQ(dz_resultset_column_count(nullptr), 0u);
    EXPECT_EQ(dz_resultset_column_type(nullptr, 0),
              static_cast<int8_t>(dztrader::ColumnType::Null));
    EXPECT_STREQ(dz_resultset_column_name(nullptr, 0), "");
    EXPECT_TRUE(dz_resultset_is_null(nullptr, 0));
    EXPECT_EQ(dz_resultset_get_int64(nullptr, 0), INT64_MAX);
    EXPECT_DOUBLE_EQ(dz_resultset_get_float64(nullptr, 0), DBL_MAX);
    EXPECT_STREQ(dz_resultset_get_string(nullptr, 0), "");
    EXPECT_FALSE(dz_resultset_get_bool(nullptr, 0));
}

TEST(ResultSetTest, BeforeFirstNextReturnsDefaults) {
    // 未 next() 即取值: current_row() == nullptr, 全部 getter 走缺省值分支
    auto* rs = make_test_rs();
    ASSERT_NE(rs, nullptr);
    for (uint32_t column = 0; column < 4; ++column) {
        EXPECT_TRUE(dz_resultset_is_null(rs, column)) << "column=" << column;
        EXPECT_EQ(dz_resultset_get_int64(rs, column), INT64_MAX) << "column=" << column;
        EXPECT_DOUBLE_EQ(dz_resultset_get_float64(rs, column), DBL_MAX) << "column=" << column;
        EXPECT_STREQ(dz_resultset_get_string(rs, column), "") << "column=" << column;
        EXPECT_FALSE(dz_resultset_get_bool(rs, column)) << "column=" << column;
    }
    dz_resultset_close(rs);
}

TEST(ResultSetTest, EmptyResultSetGettersReturnDefaults) {
    // 空结果集: next() 恒 false, 取值同「未 next」缺省分支
    auto* rs = make_empty_rs();
    ASSERT_NE(rs, nullptr);
    EXPECT_FALSE(dz_resultset_next(rs));
    EXPECT_TRUE(dz_resultset_is_null(rs, 0));
    EXPECT_EQ(dz_resultset_get_int64(rs, 0), INT64_MAX);
    EXPECT_DOUBLE_EQ(dz_resultset_get_float64(rs, 0), DBL_MAX);
    EXPECT_STREQ(dz_resultset_get_string(rs, 0), "");
    EXPECT_FALSE(dz_resultset_get_bool(rs, 0));
    dz_resultset_close(rs);
}
