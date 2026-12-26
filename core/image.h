#pragma once

#include <QMap>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace imagecxx {

enum class PixelType { UInt8, UInt16, Int16, Float32, Float64, RGB8, RGBA8, Int8, Int32, UInt32, Int64, UInt64 };

template <typename F>
decltype(auto) dispatchComponent(PixelType type, F &&apply) {
    switch (type) {
    case PixelType::UInt8: case PixelType::RGB8: case PixelType::RGBA8:
        return apply.template operator()<std::uint8_t>();
    case PixelType::Int8: return apply.template operator()<std::int8_t>();
    case PixelType::UInt16: return apply.template operator()<std::uint16_t>();
    case PixelType::Int16: return apply.template operator()<std::int16_t>();
    case PixelType::UInt32: return apply.template operator()<std::uint32_t>();
    case PixelType::Int32: return apply.template operator()<std::int32_t>();
    case PixelType::UInt64: return apply.template operator()<std::uint64_t>();
    case PixelType::Int64: return apply.template operator()<std::int64_t>();
    case PixelType::Float32: return apply.template operator()<float>();
    case PixelType::Float64: return apply.template operator()<double>();
    }
    throw std::invalid_argument("Unknown pixel type");
}

template <typename T>
T pixelCast(double value) {
    if constexpr (std::is_integral_v<T>) {
        if (std::isnan(value)) return 0;
        // 64-bit integer maxima round up to a power of two in double.
        if (value >= double(std::numeric_limits<T>::max())) return std::numeric_limits<T>::max();
        if (value <= double(std::numeric_limits<T>::lowest())) return std::numeric_limits<T>::lowest();
        value = std::round(value);
    }
    return static_cast<T>(value);
}

std::size_t bytesPerPixel(PixelType type);
QString pixelTypeName(PixelType type);
PixelType pixelTypeFromName(const QString &name);
std::size_t componentCount(PixelType type);

struct Axis {
    bool operator==(const Axis &) const = default;
    QString name;
    double spacing = 1.0;
    double origin = 0.0;
    QString unit = QStringLiteral("px");
};

struct Channel {
    bool operator==(const Channel &) const = default;
    QString name;
    std::uint32_t color = 0xffffffff;
};

struct ImageMetadata {
    bool operator==(const ImageMetadata &) const = default;
    QString name;
    QString sourcePath;
    std::vector<Axis> axes;
    // Row-major spatial direction matrix. Empty means identity. A 2D view may
    // retain its 3D plane orientation, with its complete world origin stored as
    // a JSON triple in attributes["ImageCXX.EmbeddedPlaneOrigin"]. Its Z unit is
    // retained in attributes["ImageCXX.EmbeddedPlaneZUnit"].
    std::vector<double> direction;
    std::vector<Channel> channels;
    double intensityScale = 1.0;
    double intensityOffset = 0.0;
    QString intensityUnit;
    QMap<QString, QString> attributes;
    // Sequence tags map to arrays of items, whose tags contain strings or nested sequences.
    QJsonObject dicomSequences;
    // Source snapshot retained when a derived format normalizes geometry or replaces tags.
    QJsonObject originalMetadata;
};

// Storage owns bytes independently from image views. Providers may load regions lazily.
class Storage {
public:
    virtual ~Storage() = default;
    virtual std::size_t size() const = 0;
    virtual const std::byte *data() const = 0;
    virtual std::byte *mutableData() = 0;
    virtual bool readOnly() const = 0;
    virtual QString kind() const = 0;
    virtual void read(std::size_t offset, std::span<std::byte> destination) const;
};

// X is the fastest axis. Copies share storage; mutation detaches snapshots and views.
class Image {
public:
    Image() = default;
    static Image allocate(PixelType type, std::vector<std::size_t> shape,
                          ImageMetadata metadata = {});
    static Image map(const QString &path, PixelType type, std::vector<std::size_t> shape,
                     std::size_t fileOffset = 0, ImageMetadata metadata = {});
    static Image fromStorage(PixelType type, std::vector<std::size_t> shape,
                             std::shared_ptr<Storage> storage, ImageMetadata metadata = {});

    bool empty() const { return !storage_; }
    PixelType pixelType() const { return type_; }
    const std::vector<std::size_t> &shape() const { return shape_; }
    const std::vector<std::size_t> &strides() const { return strides_; }
    std::size_t dimension(std::size_t axis) const;
    std::size_t width() const { return dimension(0); }
    std::size_t height() const { return dimension(1); }
    std::size_t depth() const { return dimension(2); }
    std::size_t channels() const { return dimension(3); }
    std::size_t frames() const { return dimension(4); }
    std::size_t pixelCount() const;
    std::size_t byteCount() const;
    bool contiguous() const;
    const ImageMetadata &metadata() const { return metadata_; }
    ImageMetadata &metadata() { return metadata_; }
    const std::byte *data() const;
    std::byte *mutableData();
    QString storageKind() const;
    double value(std::span<const std::size_t> index, std::size_t component = 0) const;
    void setValue(std::span<const std::size_t> index, double value, std::size_t component = 0);
    double sample(std::size_t x, std::size_t y, std::size_t z = 0,
                  std::size_t channel = 0, std::size_t time = 0,
                  std::size_t component = 0) const;
    Image slice(std::size_t z = 0, std::size_t channel = 0, std::size_t time = 0) const;
    // Reorder spatial indices and their coordinate basis without copying pixels.
    // C/T and storage ownership are unchanged; edits detach like other views.
    Image permutedSpatialAxes(std::array<std::size_t, 3> axes) const;
    Image region(std::span<const std::size_t> start, std::span<const std::size_t> extent) const;
    Image clone() const;
    Image materialized() const;

private:
    std::size_t byteOffset(std::span<const std::size_t> index) const;
    PixelType type_ = PixelType::UInt8;
    std::vector<std::size_t> shape_;
    std::vector<std::size_t> strides_;
    std::size_t offset_ = 0;
    std::shared_ptr<Storage> storage_;
    ImageMetadata metadata_;
};

} // namespace imagecxx
