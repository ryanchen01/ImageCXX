#include "processing/processing.h"
#include <gtest/gtest.h>

using namespace imagecxx;
using Op = CalculatorOperation;

TEST(ImageCalculator, OperationsAndSourcePreservation)
{
    auto a = Image::allocate(PixelType::UInt8, {2, 1});
    auto b = Image::allocate(PixelType::UInt8, {2, 1});
    a.metadata().sourcePath = "source.tif";
    a.setValue(std::array<std::size_t, 2>{0, 0}, 12);
    b.setValue(std::array<std::size_t, 2>{0, 0}, 6);
    a.setValue(std::array<std::size_t, 2>{1, 0}, 200);
    for (const auto &[op, expected] : std::vector<std::pair<Op, int>>{
             {Op::Add, 18}, {Op::Subtract, 6}, {Op::Multiply, 72}, {Op::Divide, 2},
             {Op::BitAnd, 4}, {Op::BitOr, 14}, {Op::BitXor, 10}, {Op::Min, 6},
             {Op::Max, 12}, {Op::Average, 9}}) {
        auto result = calculate(a, b, op);
        EXPECT_EQ(result.sample(0, 0), expected);
        EXPECT_TRUE(result.metadata().sourcePath.isEmpty());
    }
    EXPECT_EQ(calculate(a, a, Op::Add).sample(1, 0), 255);
    EXPECT_EQ(calculate(a, b, Op::Divide).sample(1, 0), 0);
    EXPECT_EQ(calculate(b, a, Op::Subtract).sample(0, 0), 0);
    EXPECT_EQ(a.sample(0, 0), 12);
    EXPECT_EQ(b.sample(0, 0), 6);
    EXPECT_EQ(a.metadata().sourcePath, "source.tif");
}

TEST(ImageCalculator, StackComponentsAndInvalidInputs)
{
    auto a = Image::allocate(PixelType::RGBA8, {2, 2, 2, 2, 2});
    const std::array<std::size_t, 5> index{1, 1, 1, 1, 1};
    a.setValue(index, 30, 2);
    a.setValue(index, 100, 3);
    auto result = calculate(a, a, Op::Add);
    EXPECT_EQ(result.value(index, 2), 60);
    EXPECT_EQ(result.value(index, 3), 100);
    auto b = Image::allocate(PixelType::Float32, a.shape());
    EXPECT_THROW(calculate(a, b, Op::Add), std::invalid_argument);
    EXPECT_THROW(calculate(a, a.slice(), Op::Add), std::invalid_argument);
    EXPECT_THROW(calculate(b, b, Op::BitAnd), std::invalid_argument);
    b.setValue(index, 1.25);
    EXPECT_DOUBLE_EQ(calculate(b, b, Op::Multiply).value(index), 1.5625);
}

TEST(ImageCalculator, FloatOutputAvoidsIntegerRoundingAndClipping)
{
    auto a = Image::allocate(PixelType::UInt8, {1, 1});
    auto b = Image::allocate(PixelType::UInt8, {1, 1});
    const std::array<std::size_t, 2> index{0, 0};
    a.setValue(index, 201);
    b.setValue(index, 2);
    EXPECT_EQ(calculate(a, b, Op::Multiply).pixelType(), PixelType::UInt8);
    const auto result = calculate(a, b, Op::Multiply, true);
    EXPECT_EQ(result.pixelType(), PixelType::Float32);
    EXPECT_EQ(result.sample(0, 0), 402);
    EXPECT_EQ(calculate(a, b, Op::Divide, true).sample(0, 0), 100.5);
    EXPECT_EQ(calculate(b, a, Op::Subtract, true).sample(0, 0), -199);
    EXPECT_EQ(calculate(a, b, Op::BitOr, true).sample(0, 0), 203);
    EXPECT_EQ(a.pixelType(), PixelType::UInt8);
}

TEST(ImageCalculator, FloatColorOutputPreservesComponentsAsChannels)
{
    auto a = Image::allocate(PixelType::RGBA8, {1, 1});
    const std::array<std::size_t, 2> index{0, 0};
    a.setValue(index, 200, 2);
    a.setValue(index, 128, 3);
    const auto result = calculate(a, a, Op::Add, true);
    EXPECT_EQ(result.pixelType(), PixelType::Float32);
    EXPECT_EQ(result.channels(), 4);
    EXPECT_EQ(result.sample(0, 0, 0, 2), 400);
    EXPECT_EQ(result.sample(0, 0, 0, 3), 128);
}
