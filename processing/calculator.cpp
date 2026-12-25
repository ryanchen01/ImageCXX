#include "processing/processing.h"
#include "core/memory.h"
#include <QCoreApplication>
#include <algorithm>
#include <numeric>
#include <stdexcept>

namespace imagecxx {

Image calculate(const Image &first, const Image &second, CalculatorOperation operation, bool floatResult,
                std::stop_token stop, Progress progress)
{
    using Op = CalculatorOperation;
    if (first.empty() || second.empty() || first.shape() != second.shape())
        throw std::invalid_argument(QCoreApplication::translate("ImageCalculator", "Images must have matching dimensions.").toStdString());
    const auto type = first.pixelType();
    if (type != second.pixelType())
        throw std::invalid_argument(QCoreApplication::translate("ImageCalculator", "Images must have the same pixel type.").toStdString());
    if ((operation == Op::BitAnd || operation == Op::BitOr || operation == Op::BitXor)
        && (type == PixelType::Float32 || type == PixelType::Float64))
        throw std::invalid_argument(QCoreApplication::translate("ImageCalculator", "AND, OR and XOR require integer pixels.").toStdString());

    const auto outputType = floatResult ? PixelType::Float32 : type;
    const auto components = componentCount(type);
    const bool splitColor = floatResult && components > 1;
    auto shape = first.shape();
    auto metadata = first.metadata();
    if (splitColor) {
        // Float32 stores one component per pixel. Preserve each color component on the channel axis.
        if (shape.size() < 4) shape.resize(4, 1);
        shape[3] *= components;
        metadata.channels.clear();
    }
    auto lock = detail::lockMemoryAllocation(stop);
    detail::checkMemoryBudget(detail::checkedImageBytes(outputType, shape), detail::availableMemoryBytes());
    auto result = Image::allocate(outputType, shape, std::move(metadata));
    lock.unlock();
    result.metadata().sourcePath.clear();

    const auto count = first.pixelCount();
    std::vector<std::size_t> index(first.shape().size()), colorIndex(shape.size());
    const auto write = [&](std::size_t k, double value) {
        if (splitColor) {
            colorIndex[3] = (index.size() > 3 ? index[3] : 0) * components + k;
            result.setValue(colorIndex, value);
        } else {
            result.setValue(index, value, k);
        }
    };
    for (std::size_t i = 0; i < count; ++i) {
        if (i % 16384 == 0) {
            if (stop.stop_requested())
                throw std::runtime_error(QCoreApplication::translate("ImageCalculator", "Calculation cancelled").toStdString());
            if (progress) progress(double(i) / count);
        }
        if (splitColor) std::copy(index.begin(), index.end(), colorIndex.begin());
        for (std::size_t k = 0; k < components; ++k) {
            const double a = first.value(index, k);
            if (type == PixelType::RGBA8 && k == 3) {
                write(k, a);
                continue;
            }
            const double b = second.value(index, k);
            double value = 0;
            switch (operation) {
            case Op::Add: value = a + b; break;
            case Op::Subtract: value = a - b; break;
            case Op::Multiply: value = a * b; break;
            case Op::Divide: value = b == 0 ? 0 : a / b; break;
            case Op::BitAnd: value = int(a) & int(b); break;
            case Op::BitOr: value = int(a) | int(b); break;
            case Op::BitXor: value = int(a) ^ int(b); break;
            case Op::Min: value = std::min(a, b); break;
            case Op::Max: value = std::max(a, b); break;
            case Op::Average: value = std::midpoint(a, b); break;
            }
            write(k, value);
        }
        for (std::size_t axis = 0; axis < index.size(); ++axis) {
            if (++index[axis] < first.shape()[axis]) break;
            index[axis] = 0;
        }
    }
    if (progress) progress(1);
    return result;
}

} // namespace imagecxx
