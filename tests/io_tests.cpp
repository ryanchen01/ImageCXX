#include "io/image_io.h"
#include "io/io_detail.h"
#include "core/memory.h"

#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QColor>
#include <QDir>
#include <QTemporaryDir>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <QScopeGuard>
#endif
#include <gtest/gtest.h>
#include <tiffio.h>
#include <dcmtk/dcmdata/dctk.h>
#include <dcmtk/dcmdata/dcrleerg.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <future>
#include <chrono>
#include <stdexcept>
#include <tuple>
#include <thread>

using namespace imagecxx;

void writeImageWithMetadata(const Image &image, const QString &path, std::stop_token stop = {},
                            IoProgress progress = {}, bool includeFullMetadata = true)
{
    imagecxx::writeImage(image, path, stop, progress, includeFullMetadata);
}

namespace {
class LazyStorage final : public Storage {
public:
    explicit LazyStorage(Image image) : image_(std::move(image)) {}
    std::size_t size() const override { return image_.byteCount(); }
    const std::byte *data() const override { return nullptr; }
    std::byte *mutableData() override { return nullptr; }
    bool readOnly() const override { return true; }
    QString kind() const override { return "Lazy"; }
    void read(std::size_t offset, std::span<std::byte> destination) const override {
        if (offset > size() || destination.size() > size() - offset) throw std::out_of_range("Invalid read");
        std::memcpy(destination.data(), image_.data() + offset, destination.size());
    }
private:
    Image image_;
};

Image fixture(PixelType type, std::vector<std::size_t> shape = {5, 3, 2})
{
    ImageMetadata metadata;
    metadata.name = "Synthetic image";
    metadata.axes = {{"X", 0.25, 10, "mm"}, {"Y", 0.5, -2, "mm"}, {"Z", 1.5, 7, "mm"}, {"C", 1, 0, ""}, {"T", 2, 0, "s"}};
    metadata.axes.resize(shape.size());
    metadata.direction = {0, -1, 0, 1, 0, 0, 0, 0, 1};
    metadata.intensityScale = 2;
    metadata.intensityOffset = -100;
    metadata.intensityUnit = "HU";
    metadata.channels = {{"Signal", 0xff00ff00}};
    metadata.attributes.insert("Experiment", "Generated test fixture");
    auto image = Image::allocate(type, shape, metadata);
    std::vector<std::size_t> index(shape.size());
    for (std::size_t pixel = 0; pixel < image.pixelCount(); ++pixel) {
        std::size_t offset = pixel;
        for (std::size_t axis = 0; axis < shape.size(); ++axis) { index[axis] = offset % shape[axis]; offset /= shape[axis]; }
        for (std::size_t component = 0; component < componentCount(type); ++component) {
            double value = static_cast<double>((pixel * 17 + component * 53) % 251);
            if (type == PixelType::UInt16) value = pixel * 1009 % 65536;
            if (type == PixelType::Int16) value = static_cast<double>(pixel * 503 % 32768) - 16000;
            if (type == PixelType::Float32 || type == PixelType::Float64) value = pixel * 0.125 - 1.75;
            image.setValue(index, value, component);
        }
    }
    return image;
}

void expectPixels(const Image &actual, const Image &expected)
{
    ASSERT_EQ(actual.pixelType(), expected.pixelType());
    ASSERT_EQ(actual.pixelCount(), expected.pixelCount());
    ASSERT_EQ(actual.byteCount(), expected.byteCount());
    EXPECT_EQ(std::memcmp(actual.data(), expected.data(), expected.byteCount()), 0);
}
} // namespace

TEST(ImageIo, ExportsLazyStorageWithoutDirectDataAccess)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto original = fixture(PixelType::UInt16, {5, 3});
    original.metadata().direction = {1, 0, 0, 1};
    const auto lazy = Image::fromStorage(original.pixelType(), original.shape(),
        std::make_shared<LazyStorage>(original), original.metadata());
    ASSERT_TRUE(lazy.contiguous());
    ASSERT_EQ(lazy.data(), nullptr);
    for (const auto *suffix : {"tif", "raw", "png", "mha", "nrrd", "nii", "dcm"}) {
        SCOPED_TRACE(suffix);
        const auto path = directory.filePath(QString("lazy.") + suffix);
        if (QString(suffix) == "dcm") writeDicom(lazy, path);
        else if (QString(suffix) == "mha") writeScientific(lazy, path);
        else writeImageWithMetadata(lazy, path);
        expectPixels(readImage(path), original);
    }
}

TEST(ImageIo, TiffPreservesEveryPixelTypeAndFiveDimensionalMetadata)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    for (const auto type : {PixelType::UInt8, PixelType::UInt16, PixelType::Int16, PixelType::Float32,
                            PixelType::Float64, PixelType::RGB8, PixelType::RGBA8}) {
        const auto original = fixture(type, {5, 3, 2, 2, 2});
        const auto path = directory.filePath(pixelTypeName(type) + ".tif");
        writeImageWithMetadata(original, path);
        const auto loaded = readImage(path);
        expectPixels(loaded, original);
        EXPECT_EQ(loaded.shape(), original.shape());
        EXPECT_EQ(loaded.metadata().axes[0].spacing, 0.25);
        EXPECT_EQ(loaded.metadata().axes[2].origin, 7);
        EXPECT_EQ(loaded.metadata().direction, original.metadata().direction);
        EXPECT_DOUBLE_EQ(loaded.metadata().intensityScale, 2);
        EXPECT_DOUBLE_EQ(loaded.metadata().intensityOffset, -100);
        EXPECT_EQ(loaded.metadata().channels[0].name, "Signal");
        EXPECT_EQ(loaded.metadata().attributes.value("Experiment"), "Generated test fixture");
    }
}

TEST(ImageIo, TiffChecksEveryPageLayoutAndReadsPartialEdgeTiles)
{
    QTemporaryDir directory;
    for (const auto *mode : {"w", "w8"}) for (bool tiled : {false, true})
        for (const auto &[samples, planar, photometric] : {
            std::tuple{3, PLANARCONFIG_CONTIG, PHOTOMETRIC_RGB},
            std::tuple{4, PLANARCONFIG_CONTIG, PHOTOMETRIC_RGB},
            std::tuple{3, PLANARCONFIG_SEPARATE, PHOTOMETRIC_RGB},
            std::tuple{4, PLANARCONFIG_SEPARATE, PHOTOMETRIC_RGB},
            std::tuple{3, PLANARCONFIG_CONTIG, PHOTOMETRIC_YCBCR},
            std::tuple{1, PLANARCONFIG_CONTIG, PHOTOMETRIC_MINISWHITE}}) {
            SCOPED_TRACE(::testing::Message() << mode << " tiled=" << tiled << " samples=" << samples
                                            << " planar=" << planar << " photo=" << photometric);
            const auto path = directory.filePath("pages.tiff");
            std::unique_ptr<TIFF, decltype(&TIFFClose)> tiff(TIFFOpen(qPrintable(path), mode), TIFFClose);
            ASSERT_NE(tiff, nullptr);
            for (int page = 0; page < 2; ++page) {
                const auto layout = page ? planar : PLANARCONFIG_CONTIG;
                TIFFSetField(tiff.get(), TIFFTAG_IMAGEWIDTH, 17);
                TIFFSetField(tiff.get(), TIFFTAG_IMAGELENGTH, 19);
                TIFFSetField(tiff.get(), TIFFTAG_BITSPERSAMPLE, 8);
                TIFFSetField(tiff.get(), TIFFTAG_SAMPLESPERPIXEL, samples);
                TIFFSetField(tiff.get(), TIFFTAG_PLANARCONFIG, layout);
                TIFFSetField(tiff.get(), TIFFTAG_PHOTOMETRIC, page ? photometric : samples == 1 ? PHOTOMETRIC_MINISBLACK : PHOTOMETRIC_RGB);
                if (samples == 4) {
                    uint16_t extra = EXTRASAMPLE_UNASSALPHA;
                    TIFFSetField(tiff.get(), TIFFTAG_EXTRASAMPLES, 1, &extra);
                }
                if (page && tiled) {
                    TIFFSetField(tiff.get(), TIFFTAG_TILEWIDTH, 16);
                    TIFFSetField(tiff.get(), TIFFTAG_TILELENGTH, 16);
                    std::vector<unsigned char> tile(static_cast<std::size_t>(TIFFTileSize(tiff.get())), 81);
                    for (int sample = 0; sample < (layout == PLANARCONFIG_SEPARATE ? samples : 1); ++sample)
                        for (uint32_t y : {0u, 16u}) for (uint32_t x : {0u, 16u})
                            ASSERT_GE(TIFFWriteTile(tiff.get(), tile.data(), x, y, 0, sample), 0);
                } else {
                    // Unsubsampled YCbCr also exercises the strip branch's page validation.
                    if (photometric == PHOTOMETRIC_YCBCR && page)
                        TIFFSetField(tiff.get(), TIFFTAG_YCBCRSUBSAMPLING, 1, 1);
                    TIFFSetField(tiff.get(), TIFFTAG_ROWSPERSTRIP, 19);
                    std::vector<unsigned char> row(static_cast<std::size_t>(TIFFScanlineSize(tiff.get())), page ? 81 : 37);
                    for (int sample = 0; sample < (layout == PLANARCONFIG_SEPARATE ? samples : 1); ++sample)
                        for (uint32_t y = 0; y < 19; ++y)
                            ASSERT_GE(TIFFWriteScanline(tiff.get(), row.data(), y, sample), 0);
                }
                ASSERT_TRUE(TIFFWriteDirectory(tiff.get()));
            }
            tiff.reset();
            if (planar != PLANARCONFIG_CONTIG || photometric != PHOTOMETRIC_RGB) {
                EXPECT_THROW(readImage(path), std::runtime_error);
            } else {
                const auto image = readImage(path);
                EXPECT_EQ(image.shape(), (std::vector<std::size_t>{17, 19, 2}));
                for (std::size_t i = 0; i < image.byteCount(); ++i)
                    EXPECT_EQ(image.data()[i], std::byte(i < 17 * 19 * samples ? 37 : 81));
            }
        }
}

TEST(ImageIo, TiffConvertsAssociatedAlphaAndChecksEveryPagesAlphaEncoding)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("alpha.tif");
    const auto write = [&](bool tiled, std::array<uint16_t, 2> alpha) {
        std::unique_ptr<TIFF, decltype(&TIFFClose)> tiff(TIFFOpen(qPrintable(path), "w"), TIFFClose);
        ASSERT_NE(tiff, nullptr);
        for (int page = 0; page < 2; ++page) {
            TIFFSetField(tiff.get(), TIFFTAG_IMAGEWIDTH, 16);
            TIFFSetField(tiff.get(), TIFFTAG_IMAGELENGTH, 16);
            TIFFSetField(tiff.get(), TIFFTAG_SAMPLESPERPIXEL, 4);
            TIFFSetField(tiff.get(), TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(tiff.get(), TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(tiff.get(), TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(tiff.get(), TIFFTAG_EXTRASAMPLES, 1, &alpha[page]);
            std::vector<std::uint8_t> pixels(16 * 16 * 4);
            for (std::size_t i = 0; i < pixels.size(); i += 4) {
                pixels[i] = 64; pixels[i + 1] = 32; pixels[i + 2] = 0;
                pixels[i + 3] = i == 0 ? 0 : 128;
            }
            if (tiled) {
                TIFFSetField(tiff.get(), TIFFTAG_TILEWIDTH, 16);
                TIFFSetField(tiff.get(), TIFFTAG_TILELENGTH, 16);
                ASSERT_GE(TIFFWriteTile(tiff.get(), pixels.data(), 0, 0, 0, 0), 0);
            } else {
                for (uint32_t y = 0; y < 16; ++y)
                    ASSERT_GE(TIFFWriteScanline(tiff.get(), pixels.data() + y * 16 * 4, y), 0);
            }
            ASSERT_TRUE(TIFFWriteDirectory(tiff.get()));
        }
    };
    for (bool tiled : {false, true}) {
        for (uint16_t alpha : {EXTRASAMPLE_ASSOCALPHA, EXTRASAMPLE_UNASSALPHA}) {
            write(tiled, {alpha, alpha});
            const auto image = readImage(path);
            ASSERT_EQ(image.pixelType(), PixelType::RGBA8);
            for (std::size_t z = 0; z < 2; ++z) {
                EXPECT_DOUBLE_EQ(image.sample(1, 0, z, 0, 0, 0), alpha == EXTRASAMPLE_ASSOCALPHA ? 128 : 64);
                EXPECT_DOUBLE_EQ(image.sample(1, 0, z, 0, 0, 1), alpha == EXTRASAMPLE_ASSOCALPHA ? 64 : 32);
                EXPECT_DOUBLE_EQ(image.sample(1, 0, z, 0, 0, 3), 128);
                EXPECT_DOUBLE_EQ(image.sample(0, 0, z, 0, 0, 0), alpha == EXTRASAMPLE_ASSOCALPHA ? 0 : 64);
                EXPECT_DOUBLE_EQ(image.sample(0, 0, z, 0, 0, 3), 0);
            }
            const auto saved = directory.filePath("straight.tif");
            writeImageWithMetadata(image, saved);
            expectPixels(readImage(saved), image);
        }
        write(tiled, {EXTRASAMPLE_UNASSALPHA, EXTRASAMPLE_ASSOCALPHA});
        EXPECT_THROW(readImage(path), std::runtime_error);
        write(tiled, {EXTRASAMPLE_UNASSALPHA, EXTRASAMPLE_UNSPECIFIED});
        EXPECT_THROW(readImage(path), std::runtime_error);
        write(tiled, {EXTRASAMPLE_UNSPECIFIED, EXTRASAMPLE_UNSPECIFIED});
        EXPECT_THROW(readImage(path), std::runtime_error);
    }
}

TEST(ImageIo, NativeNrrdPreservesSpaceUnitsAndNormalizesMixedWorldUnits)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("units.nrrd");
    for (const auto &units : {QByteArray("\"um\" \"um\" \"um\""), QByteArray("\"cm\" \"mm\" \"um\"")}) {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        const QByteArray header = "NRRD0005\ntype: ushort\ndimension: 3\nspace: left-posterior-superior\n"
            "sizes: 2 2 2\nspace directions: (0,0.5,0) (-0.5,0,0) (0,0,1)\nspace units: " + units +
            "\nspace origin: (10,20,30)\nendian: little\nencoding: raw\n\n";
        ASSERT_EQ(file.write(header), header.size());
        ASSERT_EQ(file.write(QByteArray(16, '\0')), 16);
        file.close();
        const auto image = readImage(path);
        const auto &axes = image.metadata().axes;
        if (units.startsWith("\"um\"")) {
            EXPECT_EQ(axes[0].unit, "um");
            EXPECT_EQ(axes[1].unit, "um");
            EXPECT_EQ(axes[2].unit, "um");
            EXPECT_DOUBLE_EQ(axes[0].spacing, .5);
            EXPECT_DOUBLE_EQ(axes[1].spacing, .5);
            EXPECT_DOUBLE_EQ(axes[2].spacing, 1);
            EXPECT_DOUBLE_EQ(axes[0].origin, 10);
            EXPECT_DOUBLE_EQ(axes[1].origin, 20);
            EXPECT_DOUBLE_EQ(axes[2].origin, 30);
        } else {
            for (const auto &axis : axes) EXPECT_EQ(axis.unit, "mm");
            EXPECT_DOUBLE_EQ(axes[0].spacing, .5); // X voxels move along the millimeter world axis.
            EXPECT_DOUBLE_EQ(axes[1].spacing, 5);  // Y voxels move along the centimeter world axis.
            EXPECT_DOUBLE_EQ(axes[2].spacing, .001);
            EXPECT_DOUBLE_EQ(axes[0].origin, 100);
            EXPECT_DOUBLE_EQ(axes[1].origin, 20);
            EXPECT_DOUBLE_EQ(axes[2].origin, .03);
        }
        EXPECT_EQ(image.metadata().direction, (std::vector<double>{0, -1, 0, 1, 0, 0, 0, 0, 1}));
        const auto saved = directory.filePath("roundtrip.nrrd");
        writeImageWithMetadata(image, saved);
        const auto restored = readImage(saved);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            EXPECT_EQ(restored.metadata().axes[axis].unit, axes[axis].unit);
            EXPECT_DOUBLE_EQ(restored.metadata().axes[axis].spacing, axes[axis].spacing);
            EXPECT_DOUBLE_EQ(restored.metadata().axes[axis].origin, axes[axis].origin);
        }
    }
}

TEST(ImageIo, NativeNrrdReadsSpaceTimeUnitsAndDistinguishesCustomKeys)
{
    QTemporaryDir directory;
    for (bool customKey : {false, true}) {
        const auto path = directory.filePath("time.nrrd");
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        QByteArray header = "NRRD0005\ntype: ushort\ndimension: 4\nspace: left-posterior-superior-time\n"
            "sizes: 2 2 2 2\nspace directions: (0.5,0,0,0) (0,0.5,0,0) (0,0,1,0) (0,0,0,2.5)\n"
            "space origin: (10,20,30,40)\nendian: little\nencoding: raw\n";
        header += customKey ? "space units:=custom attribute\n\n" : "space units: \"um\" \"um\" \"um\" \"ms\"\n\n";
        ASSERT_EQ(file.write(header), header.size());
        ASSERT_EQ(file.write(QByteArray(32, '\0')), 32);
        file.close();
        const auto image = readImage(path);
        ASSERT_EQ(image.shape(), (std::vector<std::size_t>{2, 2, 2, 1, 2}));
        const auto &axes = image.metadata().axes;
        for (std::size_t axis = 0; axis < 3; ++axis) EXPECT_EQ(axes[axis].unit, customKey ? "mm" : "um");
        EXPECT_EQ(axes[4].unit, customKey ? "s" : "ms");
        EXPECT_DOUBLE_EQ(axes[0].spacing, .5);
        EXPECT_DOUBLE_EQ(axes[4].spacing, 2.5);
        EXPECT_DOUBLE_EQ(axes[4].origin, 40);
    }
}

TEST(ImageIo, RawRoundTripMapsAndPreservesSidecarMetadata)
{
    QTemporaryDir directory;
    const auto original = fixture(PixelType::Float64);
    const auto path = directory.filePath("image.raw");
    writeImageWithMetadata(original, path);
    const auto loaded = readImage(path);
    expectPixels(loaded, original);
    EXPECT_EQ(loaded.storageKind(), "Memory mapped");
    EXPECT_EQ(loaded.metadata().intensityScale, 2);
    EXPECT_EQ(loaded.metadata().direction, original.metadata().direction);
}

TEST(ImageIo, RawIntegerImportsPreserveFullWidthSamples)
{
    QTemporaryDir directory;
    const auto check = [&]<typename T>(PixelType type, const QString &name) {
        SCOPED_TRACE(name.toStdString());
        EXPECT_EQ(pixelTypeName(type), name);
        const T high = std::numeric_limits<T>::max();
        const std::array<T, 4> values{std::numeric_limits<T>::lowest(), T(1), T(high - 1), high};
        QByteArray bytes(reinterpret_cast<const char *>(values.data()), sizeof(values));
        for (qsizetype i = 0; i < bytes.size(); i += sizeof(T))
            std::reverse(bytes.begin() + i, bytes.begin() + i + sizeof(T));
        QFile file(directory.filePath(name + ".bin"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(bytes), bytes.size());
        file.close();

        RawImportOptions options;
        options.pixelType = type;
        options.shape = {2, 2};
        options.byteOrder = std::endian::native == std::endian::little ? ByteOrder::BigEndian : ByteOrder::LittleEndian;
        const auto image = readImage(file.fileName(), options);
        ASSERT_EQ(image.byteCount(), sizeof(values));
        EXPECT_EQ(std::memcmp(image.data(), values.data(), sizeof(values)), 0);
        EXPECT_EQ(image.sample(0, 0), double(values.front()));
        EXPECT_EQ(image.sample(1, 1), double(high));
        for (const auto *suffix : {".raw", ".tif"}) {
            const auto path = directory.filePath(name + suffix);
            writeImageWithMetadata(image, path);
            const auto loaded = readImage(path);
            ASSERT_EQ(loaded.pixelType(), type);
            ASSERT_EQ(loaded.byteCount(), sizeof(values));
            EXPECT_EQ(std::memcmp(loaded.data(), values.data(), sizeof(values)), 0);
        }
        auto edited = image.clone();
        edited.setValue(std::array<std::size_t, 2>{0, 0}, double(high));
        EXPECT_EQ(std::memcmp(edited.data(), &high, sizeof(T)), 0);
    };
    check.template operator()<std::int8_t>(PixelType::Int8, "int8");
    check.template operator()<std::int32_t>(PixelType::Int32, "int32");
    check.template operator()<std::uint32_t>(PixelType::UInt32, "uint32");
    check.template operator()<std::int64_t>(PixelType::Int64, "int64");
    check.template operator()<std::uint64_t>(PixelType::UInt64, "uint64");
}

TEST(ImageIo, RawImportSwapsEndianSkipsHeaderAndRejectsTruncation)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("big-endian.bin");
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    const unsigned char bytes[]{'H', 'D', 0, 1, 1, 0, 0xff, 0xfe, 0x12, 0x34};
    ASSERT_EQ(file.write(reinterpret_cast<const char *>(bytes), sizeof(bytes)), static_cast<qint64>(sizeof(bytes)));
    file.close();
    RawImportOptions options;
    options.pixelType = PixelType::UInt16;
    options.shape = {2, 2};
    options.headerBytes = 2;
    options.byteOrder = ByteOrder::BigEndian;
    const auto image = readImage(path, options);
    EXPECT_EQ(image.sample(0, 0), 1);
    EXPECT_EQ(image.sample(1, 0), 256);
    EXPECT_EQ(image.sample(0, 1), 65534);
    EXPECT_EQ(image.sample(1, 1), 0x1234);
    if (std::endian::native == std::endian::little) EXPECT_EQ(image.storageKind(), "RAM");
    options.shape = {3, 2};
    EXPECT_THROW(readImage(path, options), std::exception);
    options.byteOrder = ByteOrder::Native;
    EXPECT_THROW(readImage(path, options), std::exception);
}

TEST(ImageIo, RawImportRejectsDeclaredBytesBeforeAllocation)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("short.raw");
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write("x", 1), 1);
    file.close();
    RawImportOptions options;
    options.pixelType = PixelType::UInt8;
    options.shape = {100000, 100000};
    options.memoryMap = false;
    EXPECT_THROW(readImage(path, options), std::runtime_error);
}

TEST(ImageIo, PngPreservesGray16AndRgbaWithoutPaddingBytes)
{
    QTemporaryDir directory;
    for (const auto type : {PixelType::UInt8, PixelType::UInt16, PixelType::RGB8, PixelType::RGBA8}) {
        const auto original = fixture(type, {5, 3});
        const auto path = directory.filePath(pixelTypeName(type) + ".png");
        writeImageWithMetadata(original, path);
        const auto loaded = readImage(path);
        expectPixels(loaded, original);
        EXPECT_EQ(loaded.metadata().axes[0].spacing, 0.25);
        EXPECT_EQ(loaded.metadata().intensityOffset, -100);
    }
}

TEST(ImageIo, PngReopensSingletonStackAxesAndRetainsItsPlane)
{
    QTemporaryDir directory;
    for (const auto shape : {std::vector<std::size_t>{5, 3, 1}, {5, 3, 1, 1, 1}}) for (bool implicitDirection : {false, true}) {
        auto image = fixture(PixelType::UInt16, shape);
        if (implicitDirection) image.metadata().direction.clear();
        const auto path = directory.filePath("plane.png");
        writeImageWithMetadata(image, path);
        const auto loaded = readImage(path);
        expectPixels(loaded, image);
        EXPECT_EQ(loaded.shape(), (std::vector<std::size_t>{5, 3}));
        EXPECT_EQ(loaded.metadata().direction, implicitDirection
            ? (std::vector<double>{1, 0, 0, 0, 1, 0, 0, 0, 1}) : image.metadata().direction);
        EXPECT_EQ(loaded.metadata().attributes.value("ImageCXX.EmbeddedPlaneOrigin"), "[10,-2,7]");
        EXPECT_EQ(loaded.metadata().attributes.value("ImageCXX.EmbeddedPlaneZUnit"), "mm");
    }
}

TEST(ImageIo, JpegLoadsAndUnsupportedRasterConversionsFail)
{
    QTemporaryDir directory;
    auto image = Image::allocate(PixelType::RGB8, {16, 16});
    auto *bytes = reinterpret_cast<unsigned char *>(image.mutableData());
    for (std::size_t i = 0; i < image.byteCount(); i += 3) { bytes[i] = 160; bytes[i + 1] = 80; bytes[i + 2] = 40; }
    const auto path = directory.filePath("image.jpg");
    writeImageWithMetadata(image, path);
    const auto loaded = readImage(path);
    ASSERT_EQ(loaded.pixelType(), PixelType::RGB8);
    EXPECT_NEAR(loaded.sample(5, 5, 0, 0, 0, 0), 160, 3);
    EXPECT_NEAR(loaded.sample(5, 5, 0, 0, 0, 1), 80, 3);
    EXPECT_THROW(writeImageWithMetadata(fixture(PixelType::Float32, {5, 3}), directory.filePath("float.png")), std::runtime_error);
    EXPECT_THROW(writeImageWithMetadata(fixture(PixelType::UInt16, {5, 3}), directory.filePath("gray16.jpg")), std::runtime_error);
    EXPECT_THROW(writeImageWithMetadata(fixture(PixelType::UInt8), directory.filePath("volume.png")), std::runtime_error);
}

TEST(ImageIo, ScientificFormatsPreserveNumericVolumeAndGeometry)
{
    QTemporaryDir directory;
    for (const auto extension : {"mha", "mhd", "nii", "nii.gz", "nrrd"}) {
        SCOPED_TRACE(extension);
        const auto original = fixture(PixelType::Int16);
        const auto path = directory.filePath(QString("image.") + extension);
        writeImageWithMetadata(original, path);
        const auto loaded = readImage(path);
        expectPixels(loaded, original);
        EXPECT_EQ(loaded.shape(), original.shape());
        EXPECT_NEAR(loaded.metadata().axes[0].spacing, 0.25, 1e-6);
        EXPECT_NEAR(loaded.metadata().axes[1].spacing, 0.5, 1e-6);
        EXPECT_NEAR(loaded.metadata().axes[2].spacing, 1.5, 1e-6);
        EXPECT_NEAR(loaded.metadata().axes[0].origin, 10, 1e-6);
        EXPECT_EQ(loaded.metadata().direction, original.metadata().direction);
    }
}

TEST(ImageIo, MetaImagePreservesCalibrationAndAxes)
{
    QTemporaryDir directory;
    const auto original = fixture(PixelType::Float32, {5, 3, 2, 2, 1});
    const auto path = directory.filePath("image.mha");
    writeImageWithMetadata(original, path);
    const auto loaded = readImage(path);
    expectPixels(loaded, original);
    EXPECT_EQ(loaded.shape(), original.shape());
    EXPECT_EQ(loaded.metadata().intensityScale, 2);
    EXPECT_EQ(loaded.metadata().intensityOffset, -100);
    EXPECT_EQ(loaded.metadata().axes[3].name, "C");
}

TEST(ImageIo, DicomPreservesSignedValuesCalibrationAndPatientGeometry)
{
    QTemporaryDir directory;
    const auto original = fixture(PixelType::Int16, {5, 3, 1});
    const auto path = directory.filePath("image.dcm");
    writeImageWithMetadata(original, path);
    const auto loaded = readImage(path);
    expectPixels(loaded, original);
    EXPECT_EQ(loaded.metadata().axes[0].spacing, 0.25);
    EXPECT_EQ(loaded.metadata().axes[1].spacing, 0.5);
    EXPECT_EQ(loaded.metadata().axes[0].origin, 10);
    EXPECT_EQ(loaded.metadata().axes[2].origin, 7);
    EXPECT_EQ(loaded.metadata().direction, original.metadata().direction);
    EXPECT_EQ(loaded.metadata().intensityScale, 2);
    EXPECT_EQ(loaded.metadata().intensityOffset, -100);
}

TEST(ImageIo, DicomSequenceHierarchySurvivesImportAndTiffSave)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath("sequences.dcm");
    const auto original = fixture(PixelType::UInt16, {5, 3, 1});
    writeImageWithMetadata(original, path);
    DcmFileFormat file;
    ASSERT_TRUE(file.loadFile(QFile::encodeName(path).constData()).good());
    const QByteArray text(40000, 'a');
    QJsonArray expectedItems;
    for (int index = 0; index < 2; ++index) {
        DcmItem *item = nullptr, *nested = nullptr;
        ASSERT_TRUE(file.getDataset()->findOrCreateSequenceItem(DCM_ReferencedSeriesSequence, item, index).good());
        ASSERT_TRUE(item->putAndInsertString(DCM_TextValue, text.constData()).good());
        ASSERT_TRUE(item->findOrCreateSequenceItem(DCM_ReferencedImageSequence, nested).good());
        const auto uid = QByteArray("1.2.3.") + QByteArray::number(index + 1);
        ASSERT_TRUE(nested->putAndInsertString(DCM_ReferencedSOPInstanceUID, uid.constData()).good());
        expectedItems.append(QJsonObject{{"DICOM.0040,a160", QString::fromLatin1(text)},
            {"DICOM.0008,1140", QJsonArray{QJsonObject{{"DICOM.0008,1155", QString::fromLatin1(uid)}}}}});
    }
    ASSERT_TRUE(file.getDataset()->insert(new DcmSequenceOfItems(DCM_ReferencedStudySequence)).good());
    ASSERT_TRUE(file.saveFile(QFile::encodeName(path).constData(), EXS_LittleEndianExplicit).good());

    const auto loaded = readImage(path);
    const QJsonObject expected{{"DICOM.0008,1115", expectedItems}, {"DICOM.0008,1110", QJsonArray{}}};
    EXPECT_EQ(loaded.metadata().dicomSequences, expected);
    EXPECT_FALSE(loaded.metadata().attributes.contains("DICOM.0008,1115"));
    EXPECT_FALSE(loaded.metadata().attributes.contains("DICOM.0008,1155"));
    expectPixels(loaded, original);
    const auto tiff = directory.filePath("sequences.tif");
    writeImageWithMetadata(loaded, tiff);
    EXPECT_EQ(readImage(tiff).metadata().dicomSequences, expected);
    const auto exported = directory.filePath("exported.dcm");
    writeImageWithMetadata(loaded, exported);
    EXPECT_EQ(readImage(exported).metadata().dicomSequences, expected);
    DcmFileFormat derived;
    ASSERT_TRUE(derived.loadFile(QFile::encodeName(exported).constData()).good());
    OFString sopClass;
    ASSERT_TRUE(derived.getDataset()->findAndGetOFString(DCM_SOPClassUID, sopClass).good());
    EXPECT_EQ(sopClass, UID_SecondaryCaptureImageStorage);
    EXPECT_FALSE(derived.getDataset()->tagExists(DCM_ReferencedSeriesSequence));
    EXPECT_FALSE(derived.getDataset()->tagExists(DCM_ReferencedStudySequence));
}

TEST(ImageIo, SafeExportOmitsNestedPatientMetadata)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto source = fixture(PixelType::UInt8, {5, 3});
    source.metadata().axes[0].unit = source.metadata().axes[1].unit = "mm";
    source.metadata().direction.clear();
    source.metadata().name = "Patient Name";
    source.metadata().attributes.insert("DICOM.0010,0010", "Patient Name");
    source.metadata().dicomSequences = {{"DICOM.0040,0275", QJsonArray{QJsonObject{{"DICOM.0010,0020", "Patient ID"}}}}};
    source.metadata().originalMetadata = QJsonObject{{"attributes", QJsonObject{{"DICOM.0010,0010", "Patient Name"}}}};
    for (const auto *extension : {"tif", "png", "mha", "nii", "raw", "dcm"}) {
        SCOPED_TRACE(extension);
        const auto path = directory.filePath(QString("safe.") + extension);
        if (QString(extension) == "tif") ASSERT_NO_THROW(writeImage(source, path));
        else ASSERT_NO_THROW(writeImageWithMetadata(source, path, {}, {}, false));
        const auto loaded = readImage(path);
        expectPixels(loaded, source);
        const auto description = QJsonDocument(detail::imageDescription(loaded)).toJson();
        EXPECT_FALSE(description.contains("Patient Name"));
        EXPECT_FALSE(description.contains("Patient ID"));
        EXPECT_NE(loaded.metadata().name, source.metadata().name);
    }
    const auto full = directory.filePath("full.tif");
    writeImageWithMetadata(source, full, {}, {}, true);
    EXPECT_EQ(readImage(full).metadata().dicomSequences, source.metadata().dicomSequences);
}

TEST(ImageIo, ImportAdmissionWaitCanBeCancelled)
{
    auto held = detail::lockMemoryAllocation({});
    std::promise<void> waiting;
    auto started = waiting.get_future();
    std::jthread waiter([&](std::stop_token stop) {
        waiting.set_value();
        EXPECT_THROW(detail::lockMemoryAllocation(stop), std::runtime_error);
    });
    started.wait();
    waiter.request_stop();
    waiter.join();
}

TEST(ImageIo, EverySaveFormatPreservesLargeUnicodeAndNestedMetadata)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto original = fixture(PixelType::UInt8, {5, 3});
    original.metadata().direction = {1, 0, 0, 1};
    original.metadata().intensityScale = 2.123456789123456;
    original.metadata().intensityOffset = -100.1234567891234;
    original.metadata().axes[0].name = "Horizontal";
    const auto text = QString::fromUtf8("A line\nwith  spaces, accents é and 患者 ") + QString(50000, QChar(0x60a3));
    original.metadata().attributes.insert("Long Unicode value", text);
    original.metadata().dicomSequences = {{"DICOM.0008,1115", QJsonArray{
        QJsonObject{{"DICOM.0040,a160", text}, {"DICOM.0008,1140", QJsonArray{
            QJsonObject{{"DICOM.0008,1155", "1.2.3.4"}}}}},
        QJsonObject{{"DICOM.0040,a160", "Second item"}}}}, {"DICOM.0008,1110", QJsonArray{}}};
    original.metadata().originalMetadata = detail::imageDescription(original);
    original.metadata().originalMetadata.remove("originalMetadata");
    for (const auto *extension : {"tif", "tiff", "png", "jpg", "jpeg", "mha", "mhd", "nrrd", "nhdr", "nii", "nii.gz", "dcm", "dicom", "raw", "bin"}) {
        SCOPED_TRACE(extension);
        const auto path = directory.filePath(QString("metadata.") + extension);
        ASSERT_NO_THROW(writeImageWithMetadata(original, path));
        const auto loaded = readImage(path);
        EXPECT_EQ(loaded.metadata().dicomSequences, original.metadata().dicomSequences);
        EXPECT_EQ(loaded.metadata().originalMetadata, original.metadata().originalMetadata);
        for (auto it = original.metadata().attributes.cbegin(); it != original.metadata().attributes.cend(); ++it)
            EXPECT_EQ(loaded.metadata().attributes.value(it.key()), it.value()) << it.key().toStdString();
        ASSERT_EQ(loaded.metadata().channels.size(), original.metadata().channels.size());
        EXPECT_EQ(loaded.metadata().channels[0].name, original.metadata().channels[0].name);
        EXPECT_EQ(loaded.metadata().channels[0].color, original.metadata().channels[0].color);
        EXPECT_EQ(loaded.metadata().axes[0].name, original.metadata().axes[0].name);
        EXPECT_DOUBLE_EQ(loaded.metadata().intensityScale, original.metadata().intensityScale);
        EXPECT_DOUBLE_EQ(loaded.metadata().intensityOffset, original.metadata().intensityOffset);
        EXPECT_EQ(loaded.metadata().intensityUnit, original.metadata().intensityUnit);
        if (QString(extension) != "jpg" && QString(extension) != "jpeg") expectPixels(loaded, original);
    }
}

TEST(ImageIo, DicomPrivateArchiveRetainsCompleteSourceMetadataWithoutChangingDerivedModules)
{
    QTemporaryDir directory;
    auto original = fixture(PixelType::UInt16, {5, 3, 1});
    original.metadata().attributes.insert("DICOM.0008,0016", UID_MRImageStorage);
    original.metadata().attributes.insert("DICOM.7777,0010", "ANOTHER_CREATOR");
    original.metadata().dicomSequences = {{"DICOM.0008,1110", QJsonArray{}}};
    const auto path = directory.filePath("derived.dcm");
    writeDicom(original, path);
    DcmFileFormat file;
    ASSERT_TRUE(file.loadFile(QFile::encodeName(path).constData()).good());
    OFString value;
    ASSERT_TRUE(file.getDataset()->findAndGetOFString(DCM_SOPClassUID, value).good());
    EXPECT_EQ(value, UID_SecondaryCaptureImageStorage);
    ASSERT_TRUE(file.getDataset()->findAndGetOFString(DcmTagKey(0x7777, 0x0010), value).good());
    EXPECT_EQ(value, "ANOTHER_CREATOR");
    ASSERT_TRUE(file.getDataset()->findAndGetOFString(DcmTagKey(0x7777, 0x0011), value).good());
    EXPECT_EQ(value, "IMAGECXX_METADATA");
    const Uint8 *data = nullptr;
    unsigned long length = 0;
    ASSERT_TRUE(file.getDataset()->findAndGetUint8Array(DcmTagKey(0x7777, 0x1101), data, &length).good());
    QByteArray bytes(reinterpret_cast<const char *>(data), length);
    if (bytes.endsWith('\0')) bytes.chop(1);
    EXPECT_EQ(detail::parseImageDescription(bytes), detail::imageDescription(original));
    const auto reloaded = readDicom(path);
    EXPECT_EQ(reloaded.metadata().attributes.value("DICOM.0008,0016"), UID_SecondaryCaptureImageStorage);
    EXPECT_EQ(reloaded.metadata().dicomSequences, original.metadata().dicomSequences);
    EXPECT_FALSE(reloaded.metadata().attributes.contains("DICOM.7777,0011"));
    auto sourceMetadata = detail::imageDescription(original);
    sourceMetadata.remove("originalMetadata");
    EXPECT_EQ(reloaded.metadata().originalMetadata, sourceMetadata);
    const auto second = directory.filePath("second.dcm");
    writeDicom(reloaded, second);
    EXPECT_EQ(readDicom(second).metadata().originalMetadata, sourceMetadata);
}

TEST(ImageIo, UnrepresentableMetadataDoesNotReplaceExistingFiles)
{
    QTemporaryDir directory;
    auto original = fixture(PixelType::UInt8, {5, 3});
    original.metadata().direction = {1, 0, 0, 1};
    for (const auto *extension : {"tif", "png", "jpg", "mha", "mhd", "nrrd", "nhdr", "nii", "nii.gz", "dcm", "raw"}) {
        SCOPED_TRACE(extension);
        const auto path = directory.filePath(QString("existing.") + extension);
        writeImageWithMetadata(original, path);
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        const auto before = file.readAll();
        file.close();
        auto invalid = original;
        invalid.metadata().axes[0].origin = std::numeric_limits<double>::quiet_NaN();
        EXPECT_THROW(writeImageWithMetadata(invalid, path), std::runtime_error);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        EXPECT_EQ(file.readAll(), before);
    }
    // BMP's codec drops text. Its encoded output must never replace the destination.
    const auto path = directory.filePath("unsupported.bmp");
    QFile destination(path);
    ASSERT_TRUE(destination.open(QIODevice::WriteOnly));
    ASSERT_EQ(destination.write("previous contents"), 17);
    destination.close();
    EXPECT_THROW(writeImageWithMetadata(original, path), std::runtime_error);
    ASSERT_TRUE(destination.open(QIODevice::ReadOnly));
    EXPECT_EQ(destination.readAll(), "previous contents");
}

TEST(ImageIo, LegacyUnchunkedRasterAndScientificMetadataStillLoads)
{
    QTemporaryDir directory;
    const auto original = fixture(PixelType::UInt8, {5, 3});
    auto description = detail::imageDescription(original);
    description.remove("originalMetadata");
    const auto json = QJsonDocument(description).toJson(QJsonDocument::Compact);
    const auto png = directory.filePath("legacy.png");
    QImage raster(5, 3, QImage::Format_Grayscale8);
    raster.fill(0);
    raster.setText("ImageCXX", QString::fromUtf8(json));
    ASSERT_TRUE(raster.save(png));
    const auto loaded = readImage(png);
    EXPECT_EQ(loaded.metadata().attributes, original.metadata().attributes);
    EXPECT_DOUBLE_EQ(loaded.metadata().intensityOffset, original.metadata().intensityOffset);

    const auto mha = directory.filePath("legacy.mha");
    QFile file(mha);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    const auto header = QByteArray("ObjectType = Image\nNDims = 2\nBinaryData = True\nBinaryDataByteOrderMSB = False\n"
        "DimSize = 5 3\nElementType = MET_UCHAR\nImageCXX = ") + json + "\nElementDataFile = LOCAL\n";
    ASSERT_EQ(file.write(header), header.size());
    ASSERT_EQ(file.write(reinterpret_cast<const char *>(original.data()), original.byteCount()), original.byteCount());
    file.close();
    const auto scientific = readImage(mha);
    expectPixels(scientific, original);
    EXPECT_EQ(scientific.metadata().attributes, original.metadata().attributes);
    EXPECT_EQ(scientific.metadata().intensityUnit, original.metadata().intensityUnit);
}

TEST(ImageIo, DicomSeriesOrdersPhysicalPositionsAndRejectsMixedSeries)
{
    QTemporaryDir directory;
    QStringList paths;
    for (int z : {2, 0, 1}) {
        auto slice = fixture(PixelType::UInt16, {5, 3, 1});
        slice.metadata().axes[2].origin = 7 + 1.5 * z;
        slice.metadata().attributes.insert("DICOM.0020,000e", "1.2.826.0.1.3680043.10.543.1");
        slice.metadata().attributes.insert("DICOM.0020,000d", "1.2.826.0.1.3680043.10.543.10");
        slice.setValue(std::array<std::size_t, 3>{0, 0, 0}, z * 100);
        const auto path = directory.filePath(QString("slice-%1.dcm").arg(z));
        writeImageWithMetadata(slice, path);
        paths << path;
    }
    const auto image = readDicomSeries(paths);
    EXPECT_TRUE(image.metadata().sourcePath.isEmpty());
    EXPECT_EQ(readDicomSeries({paths.front()}).metadata().sourcePath, paths.front());
    EXPECT_EQ(image.depth(), 3);
    EXPECT_EQ(image.sample(0, 0, 0), 0);
    EXPECT_EQ(image.sample(0, 0, 1), 100);
    EXPECT_EQ(image.sample(0, 0, 2), 200);
    EXPECT_EQ(image.metadata().axes[2].spacing, 1.5);
    auto different = fixture(PixelType::UInt16, {5, 3});
    const auto path = directory.filePath("other-series.dcm");
    writeImageWithMetadata(different, path);
    paths << path;
    EXPECT_THROW(readDicomSeries(paths), std::runtime_error);
    EXPECT_THROW(readDicomSeries({paths[0], paths[0]}), std::runtime_error);
}

TEST(ImageIo, ImportDiscoveryRecursesGroupsStudiesAndDeduplicatesSelections)
{
    QTemporaryDir directory;
    ASSERT_TRUE(QDir(directory.path()).mkpath("nested/deeper"));
    QStringList selected;
    // Two series in one study, plus the same series UID in a different study.
    for (const auto &[study, series] : {std::pair{1, 1}, {1, 2}, {2, 1}}) {
        for (int z : {1, 0}) {
            auto slice = fixture(PixelType::UInt16, {5, 3, 1});
            slice.metadata().axes[2].origin = 7 + 1.5 * z;
            slice.metadata().attributes.insert("DICOM.0020,000d", QString("1.2.826.0.1.3680043.10.543.%1").arg(study));
            slice.metadata().attributes.insert("DICOM.0020,000e", QString("1.2.826.0.1.3680043.10.544.%1").arg(series));
            slice.setValue(std::array<std::size_t, 3>{0, 0, 0}, study * 100 + series * 10 + z);
            const auto path = directory.filePath(QString("nested/deeper/%1-%2-%3%4")
                .arg(study).arg(series).arg(z).arg(z ? ".IMA" : ""));
            writeDicom(slice, path);
            selected.append(path);
        }
    }
    const auto raster = directory.filePath("ordinary.PNG");
    writeImageWithMetadata(fixture(PixelType::UInt16, {5, 3}), raster);
    QFile notes(directory.filePath("notes.txt"));
    ASSERT_TRUE(notes.open(QIODevice::WriteOnly)); notes.write("Not an image\n"); notes.close();
    QFile sidecar(directory.filePath("ordinary.PNG.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly)); sidecar.write("{}"); sidecar.close();

    auto plan = discoverImageImports({directory.path(), selected.front(), directory.filePath("nested")});
    ASSERT_TRUE(plan.errors.isEmpty());
    ASSERT_EQ(plan.images.size(), 4);
    int seriesCount = 0, rasterCount = 0;
    for (const auto &image : plan.images) {
        if (image.dicomBytes) {
            ++seriesCount;
            ASSERT_EQ(image.paths.size(), 2);
            const auto stack = readDicomSeries(image.paths);
            EXPECT_EQ(stack.depth(), 2);
            EXPECT_EQ(stack.sample(0, 0, 1), stack.sample(0, 0, 0) + 1);
        } else {
            ++rasterCount;
            EXPECT_EQ(image.paths, QStringList{raster});
        }
    }
    EXPECT_EQ(seriesCount, 3);
    EXPECT_EQ(rasterCount, 1);
    // Three 60-byte stacks retain 180 bytes and need one 60-byte assembly buffer.
    EXPECT_NO_THROW(checkDicomImportMemory(plan.images, 267));
    EXPECT_THROW(checkDicomImportMemory(plan.images, 266), std::length_error);
    EXPECT_THROW(checkDicomImportMemory({{{"too-large"}, std::numeric_limits<std::size_t>::max()}}, 400), std::length_error);
    // The same grouping applies when files are selected without their folders.
    plan = discoverImageImports(selected);
    ASSERT_EQ(plan.images.size(), 3);
    for (const auto &image : plan.images) EXPECT_EQ(image.paths.size(), 2);
}

TEST(ImageIo, ImportDiscoveryKeepsColorAndMultiframeDicomStandalone)
{
    QTemporaryDir directory;
    auto gray = fixture(PixelType::UInt16, {5, 3, 1});
    gray.metadata().attributes.insert("DICOM.0020,000e", "1.2.826.0.1.3680043.10.543.1");
    const auto grayPath = directory.filePath("gray.dcm");
    writeDicom(gray, grayPath);
    auto color = fixture(PixelType::RGB8, {5, 3, 1});
    color.metadata().attributes = gray.metadata().attributes;
    writeDicom(color, directory.filePath("color.dcm"));

    DcmFileFormat file;
    ASSERT_TRUE(file.loadFile(QFile::encodeName(grayPath).constData()).good());
    ASSERT_TRUE(file.getDataset()->putAndInsertString(DCM_NumberOfFrames, "2").good());
    std::array<Uint16, 30> pixels{};
    pixels[15] = 1234;
    ASSERT_TRUE(file.getDataset()->putAndInsertUint16Array(DCM_PixelData, pixels.data(), pixels.size()).good());
    const auto multiframe = directory.filePath("multiframe.dcm");
    ASSERT_TRUE(file.saveFile(QFile::encodeName(multiframe).constData(), EXS_LittleEndianExplicit).good());

    const auto plan = discoverImageImports({directory.path()});
    ASSERT_TRUE(plan.errors.isEmpty());
    ASSERT_EQ(plan.images.size(), 3);
    for (const auto &image : plan.images) {
        EXPECT_GT(image.dicomBytes, 0u);
        EXPECT_EQ(image.paths.size(), 1);
    }
    const auto stack = readDicom(multiframe);
    EXPECT_EQ(stack.depth(), 2);
    EXPECT_EQ(stack.sample(0, 0, 1), 1234);
}

TEST(ImageIo, ImportDiscoveryReportsEmptyMissingAndUnsupportedInputsAndSupportsCancellation)
{
    QTemporaryDir directory;
    auto plan = discoverImageImports({directory.path(), directory.filePath("missing")});
    EXPECT_TRUE(plan.images.isEmpty());
    EXPECT_EQ(plan.errors.size(), 2);
    QFile notes(directory.filePath("notes.txt"));
    ASSERT_TRUE(notes.open(QIODevice::WriteOnly)); notes.write("Not an image\n"); notes.close();
    plan = discoverImageImports({directory.path()});
    EXPECT_TRUE(plan.images.isEmpty());
    EXPECT_FALSE(plan.errors.isEmpty());
    // Explicit unsupported selections report their path instead of a DICOM stream error.
    plan = discoverImageImports({notes.fileName()});
    EXPECT_TRUE(plan.images.isEmpty());
    ASSERT_EQ(plan.errors.size(), 1);
    EXPECT_TRUE(plan.errors.front().contains(notes.fileName()));
    EXPECT_TRUE(plan.errors.front().contains("unsupported or invalid image format"));
    // An unknown extension can still contain a supported raster image.
    const auto png = directory.filePath("image.png");
    const auto renamed = directory.filePath("image.unknown");
    const auto original = fixture(PixelType::UInt8, {5, 3});
    writeImageWithMetadata(original, png);
    ASSERT_TRUE(QFile::rename(png, renamed));
    plan = discoverImageImports({renamed});
    EXPECT_TRUE(plan.errors.isEmpty());
    ASSERT_EQ(plan.images.size(), 1);
    EXPECT_EQ(plan.images.front().paths.front(), renamed);
    expectPixels(readImage(renamed), original);
    std::stop_source cancellation;
    EXPECT_THROW(discoverImageImports({directory.path()}, cancellation.get_token(), [&](double) {
        cancellation.request_stop();
    }), std::runtime_error);
}

TEST(ImageIo, ImportDiscoveryReportsUnreadableSlices)
{
    QTemporaryDir directory;
    const auto blocked = directory.filePath("last.IMA");
    writeDicom(fixture(PixelType::UInt16, {5, 3, 1}), blocked);
#ifdef Q_OS_WIN
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(blocked.utf16()), GENERIC_READ, 0,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    const auto close = qScopeGuard([&] { CloseHandle(handle); });
#else
    ASSERT_TRUE(QFile::setPermissions(blocked, {}));
#endif
    const auto plan = discoverImageImports({directory.path()});
#ifndef Q_OS_WIN
    ASSERT_TRUE(QFile::setPermissions(blocked, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
#endif
    EXPECT_TRUE(plan.images.isEmpty());
    EXPECT_TRUE(plan.errors.join('\n').contains(blocked));
}

TEST(ImageIo, DicomSeriesRejectsMixedPhotometricInterpretationAndIntensityUnits)
{
    QTemporaryDir directory;
    auto first = fixture(PixelType::UInt16, {5, 3, 1});
    first.metadata().attributes.insert("DICOM.0020,000e", "1.2.826.0.1.3680043.10.543.1");
    first.metadata().attributes.insert("DICOM.0020,000d", "1.2.826.0.1.3680043.10.543.10");
    const auto firstPath = directory.filePath("first.dcm"), secondPath = directory.filePath("second.dcm");
    writeDicom(first, firstPath);
    auto second = first.clone();
    second.metadata().axes[2].origin += 1.5;
    for (bool photometric : {true, false}) {
        second.metadata().attributes.insert("DICOM.0028,0004", photometric ? "MONOCHROME1" : "MONOCHROME2");
        second.metadata().intensityUnit = photometric ? first.metadata().intensityUnit : "US";
        writeDicom(second, secondPath);
        EXPECT_THROW(readDicomSeries({firstPath, secondPath}), std::runtime_error);
    }
}

TEST(ImageIo, DicomSeriesRescalesPerSliceCalibrationAndReadsPetUnits)
{
    QTemporaryDir directory;
    const std::array<double, 3> slopes{10.5, 1.0, 42.75};
    const std::array<double, 3> intercepts{-12.0, 0.0, 18.5};
    std::vector<Image> sources(3);
    for (int z : {2, 0, 1}) {
        auto slice = fixture(PixelType::Int16, {5, 3, 1});
        slice.metadata().axes[2].origin = 7.0 + 2.79 * z;
        slice.metadata().intensityScale = slopes[static_cast<std::size_t>(z)];
        slice.metadata().intensityOffset = intercepts[static_cast<std::size_t>(z)];
        slice.metadata().intensityUnit.clear();
        slice.metadata().attributes.insert("DICOM.0020,000d", "1.2.826.0.1.3680043.10.543.10");
        slice.metadata().attributes.insert("DICOM.0020,000e", "1.2.826.0.1.3680043.10.543.2");
        slice.metadata().attributes.insert("DICOM.0054,1001", "BQML");
        slice.setValue(std::array<std::size_t, 3>{0, 0, 0}, z * 100 - 50);
        writeDicom(slice, directory.filePath(QString("pet-%1.dcm").arg(z)));
        sources[static_cast<std::size_t>(z)] = std::move(slice);
    }
    const auto implicitSlopePath = directory.filePath("pet-1.dcm");
    DcmFileFormat implicitSlope;
    ASSERT_TRUE(implicitSlope.loadFile(QFile::encodeName(implicitSlopePath).constData()).good());
    ASSERT_TRUE(implicitSlope.getDataset()->findAndDeleteElement(DCM_RescaleSlope).good());
    ASSERT_TRUE(implicitSlope.saveFile(QFile::encodeName(implicitSlopePath).constData(), EXS_LittleEndianExplicit).good());

    const auto plan = discoverImageImports({directory.path()});
    ASSERT_TRUE(plan.errors.isEmpty());
    ASSERT_EQ(plan.images.size(), 1);
    ASSERT_EQ(plan.images.front().paths.size(), 3);
    EXPECT_EQ(plan.images.front().dicomBytes, 5u * 3u * 3u * sizeof(float));

    const auto volume = readDicomSeries(plan.images.front().paths);
    EXPECT_EQ(volume.pixelType(), PixelType::Float32);
    EXPECT_EQ(volume.shape(), (std::vector<std::size_t>{5, 3, 3}));
    EXPECT_DOUBLE_EQ(volume.metadata().intensityScale, 1.0);
    EXPECT_DOUBLE_EQ(volume.metadata().intensityOffset, 0.0);
    EXPECT_EQ(volume.metadata().intensityUnit, "BQML");
    EXPECT_FALSE(volume.metadata().attributes.contains("DICOM.0028,1052"));
    EXPECT_FALSE(volume.metadata().attributes.contains("DICOM.0028,1053"));
    for (std::size_t z = 0; z < 3; ++z) {
        for (std::size_t y = 0; y < 3; ++y) {
            for (std::size_t x = 0; x < 5; ++x) {
                const float expected = static_cast<float>(
                    sources[z].sample(x, y) * slopes[z] + intercepts[z]);
                EXPECT_FLOAT_EQ(static_cast<float>(volume.sample(x, y, z)), expected);
            }
        }
    }

    auto rescaleTypeOverrides = sources[0].clone();
    rescaleTypeOverrides.metadata().intensityUnit = "HU";
    const auto overridePath = directory.filePath("override.dcm");
    writeDicom(rescaleTypeOverrides, overridePath);
    EXPECT_EQ(readDicom(overridePath).metadata().intensityUnit, "HU");

    auto identity = sources[1].clone();
    identity.metadata().axes[2].origin += 2.79;
    const auto explicitSlopePath = directory.filePath("pet-identity.dcm");
    writeDicom(identity, explicitSlopePath);
    const auto identityPlan = discoverImageImports({implicitSlopePath, explicitSlopePath});
    ASSERT_TRUE(identityPlan.errors.isEmpty());
    ASSERT_EQ(identityPlan.images.size(), 1);
    EXPECT_EQ(identityPlan.images.front().dicomBytes, 2 * identity.byteCount());
    EXPECT_EQ(readDicomSeries(identityPlan.images.front().paths).pixelType(), PixelType::Int16);

    auto mismatchedUnit = sources[1].clone();
    mismatchedUnit.metadata().attributes.insert("DICOM.0054,1001", "CNTS");
    const auto mismatchPath = directory.filePath("pet-mismatch.dcm");
    writeDicom(mismatchedUnit, mismatchPath);
    EXPECT_THROW(readDicomSeries({directory.filePath("pet-0.dcm"), mismatchPath}), std::runtime_error);
}

TEST(ImageIo, DicomSeriesToleratesFloat32RoundedSlicePositionsAndRejectsTiltOrGaps)
{
    QTemporaryDir directory;
    QStringList paths;
    for (int i = 0; i < 120; ++i) {
        auto slice = fixture(PixelType::Int16, {2, 2, 1});
        slice.metadata().axes[2].origin = static_cast<double>(static_cast<float>(-754.51 + 2.79 * i));
        slice.metadata().intensityScale = 1.0;
        slice.metadata().intensityOffset = 0.0;
        slice.metadata().attributes.insert("DICOM.0020,000d", "1.2.826.0.1.3680043.10.543.10");
        slice.metadata().attributes.insert("DICOM.0020,000e", "1.2.826.0.1.3680043.10.543.3");
        const auto path = directory.filePath(QString("slice-%1.dcm").arg(i, 3, 10, QLatin1Char('0')));
        writeDicom(slice, path);
        paths.append(path);
    }

    const auto volume = readDicomSeries(paths);
    EXPECT_EQ(volume.depth(), 120u);
    EXPECT_NEAR(volume.metadata().axes[2].spacing, 2.79, 1e-5);

    auto makeSmallSeriesSlice = [&](const QString &name, double xOrigin, double zOrigin) {
        auto slice = fixture(PixelType::UInt16, {2, 2, 1});
        slice.metadata().axes[0].origin = xOrigin;
        slice.metadata().axes[2].origin = zOrigin;
        slice.metadata().attributes.insert("DICOM.0020,000d", "1.2.826.0.1.3680043.10.543.10");
        slice.metadata().attributes.insert("DICOM.0020,000e", "1.2.826.0.1.3680043.10.543.4");
        const auto path = directory.filePath(name);
        writeDicom(slice, path);
        return path;
    };

    const auto p0 = makeSmallSeriesSlice("p0.dcm", 10.0, 0.0);
    const auto p1 = makeSmallSeriesSlice("p1.dcm", 10.0, 1.5);
    const auto p2 = makeSmallSeriesSlice("p2.dcm", 10.0, 3.0);
    const auto p3Gap = makeSmallSeriesSlice("p3-gap.dcm", 10.0, 4.5);
    const auto p1Shifted = makeSmallSeriesSlice("p1-shifted.dcm", 10.05, 1.5);
    const auto p2Shifted = makeSmallSeriesSlice("p2-shifted.dcm", 10.10, 3.0);
    const auto p0Dup = makeSmallSeriesSlice("p0-dup.dcm", 10.0, 0.0);
    const auto p2Dup = makeSmallSeriesSlice("p2-dup.dcm", 10.0, 3.0);

    EXPECT_THROW(readDicomSeries({p0, p1Shifted, p2Shifted}), std::runtime_error);
    EXPECT_THROW(readDicomSeries({p0, p1, p3Gap}), std::runtime_error);
    EXPECT_THROW(readDicomSeries({p0, p0Dup, p2}), std::runtime_error);
    EXPECT_THROW(readDicomSeries({p0, p2, p2Dup}), std::runtime_error);
}

TEST(ImageIo, CompressedDicomPreservesPixelsWithMemoryAdmission)
{
    QTemporaryDir directory;
    const auto original = fixture(PixelType::UInt16, {5, 3, 1});
    const auto path = directory.filePath("compressed.dcm");
    writeDicom(original, path);
    DcmFileFormat file;
    ASSERT_TRUE(file.loadFile(QFile::encodeName(path).constData()).good());
    DcmRLEEncoderRegistration::registerCodecs();
    ASSERT_TRUE(file.chooseRepresentation(EXS_RLELossless, nullptr).good());
    ASSERT_TRUE(file.saveFile(QFile::encodeName(path).constData(), EXS_RLELossless).good());
    expectPixels(readImage(path), original);
}

TEST(ImageIo, WaitingDicomImportCanBeCancelled)
{
    using namespace std::chrono_literals;
    QTemporaryDir directory;
    const auto path = directory.filePath("image.dcm");
    writeDicom(fixture(PixelType::UInt16, {5, 3, 1}), path);
    std::promise<void> entered, release;
    auto started = entered.get_future();
    const auto released = release.get_future().share();
    auto first = std::async(std::launch::async, [&] {
        return readDicom(path, {}, [&](double p) {
            if (p == 0) { entered.set_value(); released.wait(); }
        });
    });
    EXPECT_EQ(started.wait_for(5s), std::future_status::ready);
    std::stop_source cancellation;
    auto second = std::async(std::launch::async, [&] { return readDicom(path, cancellation.get_token()); });
    EXPECT_EQ(second.wait_for(30ms), std::future_status::timeout);
    cancellation.request_stop();
    const auto cancelled = second.wait_for(1s);
    release.set_value();
    EXPECT_EQ(cancelled, std::future_status::ready);
    EXPECT_THROW(second.get(), std::runtime_error);
    EXPECT_NO_THROW(first.get());
}

TEST(ImageIo, DicomConvertsSpatialUnitsAndEmbedsTwoDimensionalRotation)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("plane.dcm");
    auto image = fixture(PixelType::UInt16, {5, 3});
    image.metadata().direction = {0, -1, 1, 0};
    for (const auto &[unit, factor] : {std::pair{"m", 1000.}, {"cm", 10.}, {"mm", 1.},
                                      {"um", .001}, {"µm", .001}, {"μm", .001}, {"nm", .000001}}) {
        for (auto &axis : image.metadata().axes) axis.unit = QString::fromUtf8(unit);
        writeImageWithMetadata(image, path);
        const auto loaded = readImage(path);
        expectPixels(loaded, image);
        for (std::size_t axis = 0; axis < 2; ++axis) {
            EXPECT_EQ(loaded.metadata().axes[axis].unit, "mm");
            EXPECT_NEAR(loaded.metadata().axes[axis].spacing, image.metadata().axes[axis].spacing * factor, 1e-12);
            EXPECT_NEAR(loaded.metadata().axes[axis].origin, image.metadata().axes[axis].origin * factor, 1e-12);
        }
        EXPECT_EQ(loaded.metadata().direction, (std::vector<double>{0, -1, 0, 1, 0, 0, 0, 0, 1}));
    }
    QFile saved(path); ASSERT_TRUE(saved.open(QIODevice::ReadOnly));
    const auto before = saved.readAll(); saved.close();
    image.metadata().axes[0].unit = "px";
    EXPECT_THROW(writeImageWithMetadata(image, path), std::runtime_error);
    ASSERT_TRUE(saved.open(QIODevice::ReadOnly)); EXPECT_EQ(saved.readAll(), before);
    saved.close();

    auto volume = fixture(PixelType::UInt16);
    for (auto &axis : volume.metadata().axes) axis.unit = "um";
    writeImageWithMetadata(volume.slice(1), path);
    const auto loaded = readImage(path);
    EXPECT_NEAR(loaded.metadata().axes[2].origin, .0085, 1e-12);
}

TEST(ImageIo, DicomRetainsMixedUnitPlanePositionThroughRasterAndTiff)
{
    QTemporaryDir directory;
    for (bool implicitDirection : {false, true}) {
        ImageMetadata metadata;
        metadata.axes = {{"X", 1, 0, "um"}, {"Y", 1, 0, "um"}, {"Z", 1, 7, "mm"}};
        if (!implicitDirection) metadata.direction = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        const auto image = Image::allocate(PixelType::UInt16, {4, 4, 2}, metadata);
        for (const auto *extension : {"dcm", "png", "tif"}) {
            const auto path = directory.filePath(QString("plane.") + extension);
            writeImageWithMetadata(image.slice(1), path);
            auto loaded = readImage(path);
            if (QString(extension) != "dcm") {
                // Cropping and slicing an already embedded plane must keep its depth unit.
                loaded = loaded.region(std::array<std::size_t, 2>{1, 1},
                                       std::array<std::size_t, 2>{2, 2}).slice();
                const auto dicom = directory.filePath("reexport.dcm");
                writeImageWithMetadata(loaded, dicom);
                loaded = readImage(dicom);
                EXPECT_NEAR(loaded.metadata().axes[0].origin, .001, 1e-12);
                EXPECT_NEAR(loaded.metadata().axes[1].origin, .001, 1e-12);
            }
            EXPECT_NEAR(loaded.metadata().axes[0].spacing, .001, 1e-12);
            EXPECT_NEAR(loaded.metadata().axes[1].spacing, .001, 1e-12);
            EXPECT_DOUBLE_EQ(loaded.metadata().axes[2].origin, 8);
        }
    }
}

TEST(ImageIo, NiftiPreservesSingletonSpatialAxisAndObliquePlane)
{
    QTemporaryDir directory;
    auto image = fixture(PixelType::UInt16, {5, 3, 1});
    image.metadata().direction = {1, 0, 0, 0, 0, -1, 0, 1, 0};
    for (const auto *extension : {"nii", "nii.gz"}) {
        const auto path = directory.filePath(QString("plane.") + extension);
        writeImageWithMetadata(image, path);
        const auto loaded = readImage(path);
        expectPixels(loaded, image);
        EXPECT_EQ(loaded.shape(), image.shape());
        EXPECT_EQ(loaded.metadata().direction, image.metadata().direction);
        ASSERT_EQ(loaded.metadata().axes.size(), 3u);
        EXPECT_DOUBLE_EQ(loaded.metadata().axes[2].origin, 7);
        EXPECT_DOUBLE_EQ(loaded.metadata().axes[2].spacing, 1.5);
    }
}

TEST(ImageIo, ImageJHyperstackUsesChannelFastestPageOrder)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("imagej.tif");
    TIFF *tiff = TIFFOpen(path.toLocal8Bit().constData(), "w");
    ASSERT_NE(tiff, nullptr);
    for (int page = 0; page < 8; ++page) {
        TIFFSetField(tiff, TIFFTAG_IMAGEWIDTH, 2);
        TIFFSetField(tiff, TIFFTAG_IMAGELENGTH, 2);
        TIFFSetField(tiff, TIFFTAG_BITSPERSAMPLE, 16);
        TIFFSetField(tiff, TIFFTAG_SAMPLESPERPIXEL, 1);
        TIFFSetField(tiff, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(tiff, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
        TIFFSetField(tiff, TIFFTAG_ROWSPERSTRIP, 2);
        TIFFSetField(tiff, TIFFTAG_IMAGEDESCRIPTION, "ImageJ=1.54\nimages=8\nchannels=2\nslices=2\nframes=2\nunit=um\nspacing=2.5\n");
        const std::array<std::uint16_t, 2> row{static_cast<std::uint16_t>(page * 10), static_cast<std::uint16_t>(page * 10 + 1)};
        for (int y = 0; y < 2; ++y) ASSERT_GE(TIFFWriteScanline(tiff, const_cast<std::uint16_t *>(row.data()), y, 0), 0);
        ASSERT_TRUE(TIFFWriteDirectory(tiff));
    }
    TIFFClose(tiff);
    const auto image = readImage(path);
    EXPECT_EQ(image.shape(), (std::vector<std::size_t>{2, 2, 2, 2, 2}));
    EXPECT_EQ(image.sample(0, 0, 0, 1, 0), 10);
    EXPECT_EQ(image.sample(0, 0, 1, 0, 0), 20);
    EXPECT_EQ(image.sample(0, 0, 1, 1, 1), 70);
    EXPECT_EQ(image.metadata().axes[2].spacing, 2.5);
}

TEST(ImageIo, CancellationAndCorruptFilesReportErrors)
{
    QTemporaryDir directory;
    const auto validPath = directory.filePath("valid.tif");
    writeImageWithMetadata(fixture(PixelType::UInt8), validPath);
    std::stop_source cancellation;
    cancellation.request_stop();
    EXPECT_THROW(readImage(validPath, {}, cancellation.get_token()), std::runtime_error);
    EXPECT_THROW(writeImageWithMetadata(fixture(PixelType::UInt8), directory.filePath("cancel.tif"), cancellation.get_token()), std::runtime_error);
    const auto path = directory.filePath("corrupt.png");
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("This is not an image");
    file.close();
    EXPECT_THROW(readImage(path), std::runtime_error);
}

TEST(ImageIo, CancelledTiffExportPreservesThePreviousFile)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("existing.tif");
    const auto original = fixture(PixelType::UInt8, {5, 3, 2});
    writeImageWithMetadata(original, path);
    std::stop_source cancellation;
    const auto replacement = fixture(PixelType::Float32, {5, 3, 4});
    EXPECT_THROW(writeImageWithMetadata(replacement, path, cancellation.get_token(), [&cancellation](double progress) {
        if (progress > 0.1) cancellation.request_stop();
    }), std::runtime_error);
    expectPixels(readImage(path), original);
}

TEST(ImageIo, HighBitDepthColorIsRejectedWithoutSilentConversion)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("color16.png");
    QImage image(2, 2, QImage::Format_RGBA64);
    image.fill(QColor::fromRgba64(65535, 12345, 54321, 65535));
    ASSERT_TRUE(image.save(path));
    EXPECT_THROW(readImage(path), std::runtime_error);
}

TEST(ImageIo, CancelledExportsPreserveExistingScientificRasterAndDicomFiles)
{
    QTemporaryDir directory;
    for (const auto extension : {"png", "jpg", "mha", "mhd", "nii", "nii.gz", "nrrd", "nhdr", "dcm"}) {
        SCOPED_TRACE(extension);
        const auto path = directory.filePath(QString("existing.") + extension);
        const bool twoDimensional = QString(extension) == "png" || QString(extension) == "jpg" || QString(extension) == "dcm";
        const auto original = fixture(PixelType::UInt8, twoDimensional ? std::vector<std::size_t>{5, 3} : std::vector<std::size_t>{5, 3, 2});
        writeImageWithMetadata(original, path);
        QFile beforeFile(path);
        ASSERT_TRUE(beforeFile.open(QIODevice::ReadOnly));
        const auto before = beforeFile.readAll();
        beforeFile.close();
        const auto baseline = readImage(path);
        auto replacement = original.clone();
        std::fill_n(replacement.mutableData(), replacement.byteCount(), std::byte{255});
        std::stop_source cancellation;
        EXPECT_THROW(writeImageWithMetadata(replacement, path, cancellation.get_token(), [&cancellation](double progress) {
            if (progress > .8) cancellation.request_stop();
        }), std::runtime_error);
        QFile afterFile(path);
        ASSERT_TRUE(afterFile.open(QIODevice::ReadOnly));
        EXPECT_EQ(afterFile.readAll(), before);
        expectPixels(readImage(path), baseline);
    }
}

TEST(ImageIo, RawSaveRefusesToOverwriteEitherPartAndCleansCancelledFreshPair)
{
    QTemporaryDir directory;
    const auto path = directory.filePath("original.raw");
    const auto original = fixture(PixelType::UInt16);
    writeImageWithMetadata(original, path);
    QFile sidecar(path + ".json");
    ASSERT_TRUE(sidecar.open(QIODevice::ReadOnly));
    const auto metadata = sidecar.readAll();
    sidecar.close();
    EXPECT_THROW(writeImageWithMetadata(fixture(PixelType::Float64), path), std::runtime_error);
    expectPixels(readImage(path), original);
    ASSERT_TRUE(sidecar.open(QIODevice::ReadOnly));
    EXPECT_EQ(sidecar.readAll(), metadata);
    sidecar.close();
    ASSERT_TRUE(QFile::remove(path));
    EXPECT_THROW(writeImageWithMetadata(original, path), std::runtime_error);
    ASSERT_TRUE(sidecar.open(QIODevice::ReadOnly));
    EXPECT_EQ(sidecar.readAll(), metadata);
    const auto cancelled = directory.filePath("cancelled.raw");
    std::stop_source cancellation;
    EXPECT_THROW(writeImageWithMetadata(original, cancelled, cancellation.get_token(), [&cancellation](double progress) {
        if (progress > .8) cancellation.request_stop();
    }), std::runtime_error);
    EXPECT_FALSE(QFile::exists(cancelled));
    EXPECT_FALSE(QFile::exists(cancelled + ".json"));
}

TEST(ImageIo, DetachedScientificReplacementRetainsReferencedPayloads)
{
    QTemporaryDir directory;
    for (const auto extension : {"mhd", "nhdr"}) {
        SCOPED_TRACE(extension);
        const auto path = directory.filePath(QString("image.") + extension);
        const auto backup = directory.filePath(QString("previous.") + extension);
        const auto original = fixture(PixelType::UInt16);
        writeImageWithMetadata(original, path);
        ASSERT_TRUE(QFile::copy(path, backup));
        const auto replacement = fixture(PixelType::Float64);
        writeImageWithMetadata(replacement, path);
        expectPixels(readImage(path), replacement);
        expectPixels(readImage(backup), original);
        const auto before = QDir(directory.path()).entryList(QDir::Files);
        std::stop_source cancellation;
        EXPECT_THROW(writeImageWithMetadata(original, path, cancellation.get_token(), [&cancellation](double progress) {
            if (progress > .8) cancellation.request_stop();
        }), std::runtime_error);
        EXPECT_EQ(QDir(directory.path()).entryList(QDir::Files), before);
    }
}

TEST(ImageIo, DetachedScientificExportsCopyMultiplePayloadChunks)
{
    auto image = Image::allocate(PixelType::UInt8, {1024, 1024, 5});
    auto *pixels = image.mutableData();
    // Incompressible bytes keep the on-disk payload larger than a copy chunk.
    std::uint32_t random = 123456789;
    for (std::size_t i = 0; i < image.byteCount(); ++i) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        pixels[i] = static_cast<std::byte>(random & 0xff);
    }
    for (const auto extension : {"mhd", "nhdr"}) {
        SCOPED_TRACE(extension);
        QTemporaryDir directory;
        ASSERT_TRUE(directory.isValid());
        const auto path = directory.filePath(QString("image.") + extension);
        ASSERT_NO_THROW(writeImageWithMetadata(image, path));
        const auto payloads = QDir(directory.path()).entryList({"*.imagecxx-*"}, QDir::Files);
        ASSERT_EQ(payloads.size(), 1);
        EXPECT_GT(QFileInfo(directory.filePath(payloads.front())).size(), 4 * 1024 * 1024);
        expectPixels(readImage(path), image);
    }
}

TEST(ImageIo, DetachedScientificFailuresCleanUnpublishedPayloads)
{
    const auto image = fixture(PixelType::UInt16);
    for (const auto extension : {"mhd", "nhdr"}) {
        SCOPED_TRACE(extension);
        QTemporaryDir directory;
        ASSERT_TRUE(directory.isValid());
        QDir parent(directory.path());
        const auto path = directory.filePath(QString("image.") + extension);
        std::stop_source cancellation;
        EXPECT_THROW(writeImageWithMetadata(image, path, cancellation.get_token(), [&cancellation](double progress) {
            if (progress > .8) cancellation.request_stop();
        }), std::runtime_error);
        EXPECT_TRUE(parent.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());

        // A directory at the header path rejects publication after payload copy.
        ASSERT_TRUE(parent.mkdir(QFileInfo(path).fileName()));
        QFile sentinel(QDir(path).filePath("keep.txt"));
        ASSERT_TRUE(sentinel.open(QIODevice::WriteOnly));
        ASSERT_EQ(sentinel.write("keep"), 4);
        sentinel.close();
        const auto before = parent.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
        EXPECT_THROW(writeImageWithMetadata(image, path), std::runtime_error);
        EXPECT_EQ(parent.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), before);
        ASSERT_TRUE(sentinel.open(QIODevice::ReadOnly));
        EXPECT_EQ(sentinel.readAll(), "keep");
    }
}

TEST(ImageIo, ObliqueSliceRetainsPatientPlaneThroughDicomAndTiff)
{
    QTemporaryDir directory;
    auto volume = fixture(PixelType::Int16);
    volume.metadata().direction = {1, 0, 0, 0, 0, -1, 0, 1, 0};
    const auto slice = volume.slice(1);
    ASSERT_TRUE(slice.metadata().attributes.contains("ImageCXX.EmbeddedPlaneOrigin"));
    const auto dicomPath = directory.filePath("slice.dcm");
    writeImageWithMetadata(slice, dicomPath);
    const auto dicom = readImage(dicomPath);
    expectPixels(dicom, slice.clone());
    EXPECT_EQ(dicom.metadata().direction, volume.metadata().direction);
    EXPECT_DOUBLE_EQ(dicom.metadata().axes[0].origin, 10);
    EXPECT_DOUBLE_EQ(dicom.metadata().axes[1].origin, -3.5);
    EXPECT_DOUBLE_EQ(dicom.metadata().axes[2].origin, 7);
    const auto tiffPath = directory.filePath("slice.tif");
    writeImageWithMetadata(slice, tiffPath);
    const auto tiff = readImage(tiffPath);
    expectPixels(tiff, slice.clone());
    EXPECT_EQ(tiff.metadata().direction, slice.metadata().direction);
    EXPECT_EQ(tiff.metadata().attributes.value("ImageCXX.EmbeddedPlaneOrigin"), slice.metadata().attributes.value("ImageCXX.EmbeddedPlaneOrigin"));
    const auto scientificPath = directory.filePath("slice.mha");
    EXPECT_THROW(writeImageWithMetadata(slice, scientificPath), std::runtime_error);
    EXPECT_FALSE(QFile::exists(scientificPath));
}

TEST(ImageIo, NiftiPreservesStoredTypesAndStandardIntensityCalibration)
{
    QTemporaryDir directory;
    for (const auto type : {PixelType::UInt8, PixelType::UInt16, PixelType::Int16, PixelType::Float32, PixelType::Float64}) {
        for (const auto extension : {"nii", "nii.gz"}) {
            const auto original = fixture(type);
            const auto path = directory.filePath(pixelTypeName(type) + "." + extension);
            writeImageWithMetadata(original, path);
            const auto loaded = readImage(path);
            expectPixels(loaded, original);
            EXPECT_DOUBLE_EQ(loaded.metadata().intensityScale, 2);
            EXPECT_DOUBLE_EQ(loaded.metadata().intensityOffset, -100);
            EXPECT_DOUBLE_EQ(loaded.sample(1, 1) * loaded.metadata().intensityScale + loaded.metadata().intensityOffset,
                             original.sample(1, 1) * original.metadata().intensityScale + original.metadata().intensityOffset);
        }
    }
}

TEST(ImageIo, NiftiConvertsSpatialAndTimeUnitsWithoutChangingPixels)
{
    QTemporaryDir directory;
    auto original = fixture(PixelType::UInt16, {5, 3, 2, 1, 2});
    for (std::size_t axis = 0; axis < 3; ++axis) original.metadata().axes[axis].unit = QString::fromUtf8("µm");
    original.metadata().axes[4].unit = "ms";
    const auto path = directory.filePath("microscopy.nii.gz");
    writeImageWithMetadata(original, path);
    const auto loaded = readImage(path);
    expectPixels(loaded, original);
    EXPECT_EQ(loaded.shape(), original.shape());
    EXPECT_EQ(loaded.metadata().axes[0].unit, "mm");
    EXPECT_NEAR(loaded.metadata().axes[0].spacing, .00025, 1e-10);
    EXPECT_NEAR(loaded.metadata().axes[1].spacing, .0005, 1e-10);
    EXPECT_NEAR(loaded.metadata().axes[2].spacing, .0015, 1e-9);
    EXPECT_NEAR(loaded.metadata().axes[0].origin, .01, 1e-9);
    EXPECT_EQ(loaded.metadata().axes[4].unit, "s");
    EXPECT_NEAR(loaded.metadata().axes[4].spacing, .002, 1e-9);
    auto invalid = original;
    invalid.metadata().axes[0].unit = "px";
    EXPECT_THROW(writeImageWithMetadata(invalid, path), std::runtime_error);
    expectPixels(readImage(path), loaded);
    invalid = original;
    invalid.metadata().intensityScale = 0;
    EXPECT_THROW(writeImageWithMetadata(invalid, directory.filePath("zero-slope.nii")), std::runtime_error);
    EXPECT_FALSE(QFile::exists(directory.filePath("zero-slope.nii")));
    auto color = fixture(PixelType::RGB8);
    EXPECT_THROW(writeImageWithMetadata(color, directory.filePath("calibrated-color.nii")), std::runtime_error);
    color.metadata().intensityScale = 1;
    color.metadata().intensityOffset = 0;
    const auto colorPath = directory.filePath("color.nii");
    writeImageWithMetadata(color, colorPath);
    expectPixels(readImage(colorPath), color);
}

TEST(ImageIo, DicomReexportPreservesMonochromeOneAndStoredSamples)
{
    QTemporaryDir directory;
    auto original = fixture(PixelType::UInt16, {5, 3, 1});
    original.metadata().attributes.insert("DICOM.0028,0004", "MONOCHROME1");
    const auto firstPath = directory.filePath("first.dcm");
    writeImageWithMetadata(original, firstPath);
    const auto first = readImage(firstPath);
    EXPECT_EQ(first.metadata().attributes.value("DICOM.0028,0004"), "MONOCHROME1");
    expectPixels(first, original);
    const auto secondPath = directory.filePath("second.dcm");
    writeImageWithMetadata(first, secondPath);
    const auto second = readImage(secondPath);
    EXPECT_EQ(second.metadata().attributes.value("DICOM.0028,0004"), "MONOCHROME1");
    expectPixels(second, original);
}

TEST(ImageIo, DefaultExportRetainsValidatedPhotometricInterpretation)
{
    QTemporaryDir directory;
    for (const auto *photometric : {"MONOCHROME1", "MONOCHROME2", "Patient Name"}) {
        for (const auto *extension : {"dcm", "tif", "raw"}) {
            SCOPED_TRACE(photometric);
            SCOPED_TRACE(extension);
            auto source = fixture(PixelType::UInt16, {5, 3});
            source.metadata().attributes.insert("DICOM.0028,0004", photometric);
            const auto path = directory.filePath(QString(photometric) + "." + extension);
            ASSERT_NO_THROW(writeImage(source, path));
            const auto loaded = readImage(path);
            expectPixels(loaded, source);
            const auto value = loaded.metadata().attributes.value("DICOM.0028,0004");
            if (QString(photometric) == "Patient Name") EXPECT_NE(value, photometric);
            else EXPECT_EQ(value, photometric);
            EXPECT_FALSE(loaded.metadata().attributes.contains("Experiment"));
        }
    }
}

TEST(ImageIo, DefaultExportRetainsObliquePlaneGeometry)
{
    QTemporaryDir directory;
    auto volume = fixture(PixelType::Int16);
    volume.metadata().direction = {1, 0, 0, 0, 0, -1, 0, 1, 0};
    volume.metadata().axes[2].unit = QString::fromUtf8("μm");
    const auto slice = volume.slice(1);
    for (const auto *extension : {"dcm", "tif", "raw"}) {
        SCOPED_TRACE(extension);
        const auto path = directory.filePath(QString("slice.") + extension);
        ASSERT_NO_THROW(writeImage(slice, path));
        const auto loaded = readImage(path);
        expectPixels(loaded, slice);
        EXPECT_EQ(loaded.metadata().direction, slice.metadata().direction);
        if (QString(extension) == "dcm") {
            EXPECT_DOUBLE_EQ(loaded.metadata().axes[0].origin, 10);
            EXPECT_DOUBLE_EQ(loaded.metadata().axes[1].origin, -3.5);
            EXPECT_DOUBLE_EQ(loaded.metadata().axes[2].origin, .007);
        } else {
            EXPECT_EQ(loaded.metadata().attributes.value("ImageCXX.EmbeddedPlaneOrigin"),
                      slice.metadata().attributes.value("ImageCXX.EmbeddedPlaneOrigin"));
            EXPECT_EQ(loaded.metadata().attributes.value("ImageCXX.EmbeddedPlaneZUnit"), "um");
        }
    }
    auto invalid = slice.clone();
    invalid.metadata().attributes.insert("ImageCXX.EmbeddedPlaneOrigin", "[1,2,3,\"Patient Name\"]");
    invalid.metadata().attributes.insert("ImageCXX.EmbeddedPlaneZUnit", "Patient ID");
    const auto path = directory.filePath("invalid.tif");
    writeImage(invalid, path);
    const auto loaded = readImage(path);
    EXPECT_FALSE(loaded.metadata().attributes.contains("ImageCXX.EmbeddedPlaneOrigin"));
    EXPECT_FALSE(loaded.metadata().attributes.contains("ImageCXX.EmbeddedPlaneZUnit"));
}

TEST(ImageIo, DefaultExportNormalizesUnicodeMicrometerAndMicrosecondUnits)
{
    for (const auto *micro : {"µ", "μ"}) {
        QTemporaryDir directory;
        for (const auto *extension : {"tif", "raw", "nii", "dcm"}) {
            SCOPED_TRACE(micro);
            SCOPED_TRACE(extension);
            auto source = fixture(PixelType::UInt16, QString(extension) == "dcm"
                ? std::vector<std::size_t>{5, 3} : std::vector<std::size_t>{5, 3, 2, 1, 2});
            for (std::size_t axis = 0; axis < std::min<std::size_t>(3, source.shape().size()); ++axis)
                source.metadata().axes[axis].unit = QString::fromUtf8(micro) + "m";
            if (source.shape().size() == 5) source.metadata().axes[4].unit = QString::fromUtf8(micro) + "s";
            const auto path = directory.filePath(QString("image.") + extension);
            ASSERT_NO_THROW(writeImage(source, path));
            const auto loaded = readImage(path);
            expectPixels(loaded, source);
            if (QString(extension) == "nii" || QString(extension) == "dcm") {
                EXPECT_EQ(loaded.metadata().axes[0].unit, "mm");
                EXPECT_NEAR(loaded.metadata().axes[0].spacing, .00025, 1e-10);
                if (QString(extension) == "nii") {
                    EXPECT_EQ(loaded.metadata().axes[4].unit, "s");
                    EXPECT_NEAR(loaded.metadata().axes[4].spacing, .000002, 1e-12);
                }
            } else {
                EXPECT_EQ(loaded.metadata().axes[0].unit, "um");
                EXPECT_EQ(loaded.metadata().axes[4].unit, "us");
            }
        }
    }
}

TEST(ImageIo, FormatDicomTagResolvesKnownUnknownAndNonDicomKeys)
{
    EXPECT_EQ(formatDicomTag(QStringLiteral("DICOM.0010,0010")), QStringLiteral("(0010,0010) Patient Name"));
    EXPECT_EQ(formatDicomTag(QStringLiteral("DICOM.0009,1001")), QStringLiteral("(0009,1001)"));
    EXPECT_TRUE(formatDicomTag(QStringLiteral("nifti_type")).isEmpty());
}
