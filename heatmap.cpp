#define NOMINMAX

#include <charconv>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <system_error>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <windows.h>
#include <string_view>
#include <vector>

using Clock = std::chrono::steady_clock;
using WallClock = std::chrono::system_clock;
namespace fs = std::filesystem;

template<class Number>
Number parseNumber(std::string text)
{
    Number value{};
    const char* first = text.data();
    const char* end = first + text.size();
    if (text.size() > 1 && text[0] == '+' && text[1] >= '0' && text[1] <= '9')
        ++first;
    const auto [last, error] = std::from_chars(first, end, value);
    if (error != std::errc{} || last != end)
        throw std::invalid_argument("Invalid number: " + text);
    return value;
}

std::size_t positiveArgument(const char* argument)
{
    const auto value = parseNumber<std::size_t>(argument);
    if (value == 0)
        throw std::invalid_argument("Expected a positive integer");
    return value;
}

double milliseconds(Clock::duration elapsed)
{
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

void printTime(std::ostream& out, const char* label, WallClock::time_point time)
{
    const auto second = std::chrono::floor<std::chrono::seconds>(time);
    const std::time_t value = WallClock::to_time_t(second);
    std::tm localTime{};
    if (::localtime_s(&localTime, &value) != 0)
        throw std::runtime_error("Cannot convert local time");
    out << label << std::put_time(&localTime, "%Y-%m-%d %H:%M:%S")
        << '.' << std::setfill('0') << std::setw(3)
        << std::chrono::duration_cast<std::chrono::milliseconds>(time - second).count()
        << std::setfill(' ') << '\n';
}

using Intensity = std::uint64_t;
constexpr auto maxIntensity = std::numeric_limits<Intensity>::max();

struct Source {
    std::int64_t x;
    std::int64_t y;
    Intensity radius;
    Intensity intensity;
};

enum class Mode { single, race, mutex };

Intensity distance(std::int64_t a, std::int64_t b)
{
    if (a >= b)
        return static_cast<Intensity>(a) - static_cast<Intensity>(b);
    return static_cast<Intensity>(b) - static_cast<Intensity>(a);
}

class HeatMap {
public:
    HeatMap(std::size_t width, std::size_t height) : width_(width), height_(height)
    {
        if (width == 0 || height == 0)
            throw std::invalid_argument("Map dimensions must be positive");
        if (width > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
            height > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
            width > cells_.max_size() / height)
            throw std::length_error("Map is too large");
        cells_.resize(width * height);
    }

    void build(const std::vector<Source>& sources, Mode mode, std::size_t workers)
    {
        if (mode == Mode::single) {
            addSources(sources, 0, sources.size(), mode);
            return;
        }

        workers = std::min(workers, sources.size());
        if (workers == 0)
            return;
        std::vector<std::exception_ptr> errors(workers);
        std::vector<std::jthread> threads;
        threads.reserve(workers);
        
        std::size_t begin = 0;
        for (std::size_t worker = 0; worker < workers; ++worker) {
            const std::size_t count = sources.size() /workers+ (worker < sources.size() % workers);
            threads.emplace_back([&, worker, begin, count] {
                try {
                    addSources(sources, begin, begin + count, mode);
                } catch (...) {
                    errors[worker] = std::current_exception();
                }
            });
            begin += count;
        }
        for (auto& thread : threads)
            thread.join();
        for (const auto& error : errors)
            if (error)
                std::rethrow_exception(error);
    }

    Intensity at(std::size_t x, std::size_t y) const
    {
        if (x >= width_ || y >= height_)
            throw std::out_of_range("Cell coordinates are outside the map");
        return cells_[y * width_ + x];
    }

    std::pair<Intensity, Intensity> minMax() const
    {
        const auto [minimum, maximum] = std::minmax_element(cells_.begin(), cells_.end());
        return {*minimum, *maximum};
    }

    void save(const fs::path& matrixPath, const fs::path& ppmPath, Intensity maximum) const
    {
        std::ofstream matrix(matrixPath);
        matrix.exceptions(std::ios::failbit | std::ios::badbit);
        std::ofstream ppm(ppmPath);
        ppm.exceptions(std::ios::failbit | std::ios::badbit);
        ppm << "P3\n" << width_ << ' ' << height_ << "\n255\n";

        for (std::size_t y = 0; y < height_; ++y) {
            for (std::size_t x = 0; x < width_; ++x) {
                if (x != 0) {
                    matrix << ' ';
                    ppm << ' ';
                }
                const auto value = at(x, y);
                matrix << value;
                ppm << red(value, maximum) << " 0 0";
            }
            matrix << '\n';
            ppm << '\n';
        }
        matrix.close();
        ppm.close();
    }

private:
    static unsigned red(Intensity value, Intensity maximum)
    {
        if (maximum == 0)
            return 0;
        if (value <= maxIntensity / 255)
            return static_cast<unsigned>(255 * value / maximum);


        for (unsigned r = 255; r > 0; --r) {
            const auto threshold = (maximum / 255) * r + ((maximum % 255) * r + 254) / 255;
            if (value >= threshold)
                return r;
        }
        return 0;
    }

    void addToCell(Intensity& cell, Intensity amount, Mode mode)
    {
        std::unique_lock lock(mutex_, std::defer_lock);
        if (mode == Mode::mutex)
            lock.lock();

        const Intensity old = cell;
        if (amount > maxIntensity - old)
            throw std::overflow_error("Cell sum exceeds uint64_t");
        cell = old + amount;
    }

    void addSources(const std::vector<Source>& sources, std::size_t begin,
                    std::size_t end, Mode mode)
    {
        for (std::size_t i = begin; i < end; ++i) {
            const auto& source = sources[i];
            if (source.intensity == 0)
                continue;
            for (std::size_t y = 0; y < height_; ++y) {
                const auto dy = distance(static_cast<std::int64_t>(y), source.y);
                if (dy > source.radius)
                    continue;
                const auto remaining = source.radius - dy;
                for (std::size_t x = 0; x < width_; ++x) {
                    const auto dx = distance(static_cast<std::int64_t>(x), source.x);
                    if (dx > remaining)
                        continue;

                    const auto difference = remaining - dx;
                    if (difference == maxIntensity ||
                        source.intensity > maxIntensity / (difference + 1))
                        throw std::overflow_error("Source contribution exceeds uint64_t");
                    addToCell(cells_[y * width_ + x], source.intensity * (difference + 1), mode);
                }
            }
        }
    }

    std::size_t width_;
    std::size_t height_;
    std::vector<Intensity> cells_;
    std::mutex mutex_;
};

std::vector<Source> readSources(const fs::path& path)
{
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("Cannot open sources file");

    std::vector<Source> sources;
    std::string x, y, radius, intensity;
    while (input >> x) {
        if (!(input >> y >> radius >> intensity))
            throw std::runtime_error("Expected four numbers for each source");
        sources.push_back({parseNumber<std::int64_t>(x), parseNumber<std::int64_t>(y),
                           parseNumber<Intensity>(radius), parseNumber<Intensity>(intensity)});
    }
    if (input.bad() || !input.eof())
        throw std::runtime_error("Cannot read sources file");
    return sources;
}

Mode parseMode(std::string_view value)
{
    if (value == "single") return Mode::single;
    if (value == "race") return Mode::race;
    if (value == "mutex") return Mode::mutex;
    throw std::invalid_argument("Mode must be single, race or mutex");
}

int main(int argc, char* argv[])
{
    const auto start = Clock::now();
    const auto startWall = WallClock::now();
    try {
        if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--test")) {
            const auto check = [](bool condition, const char* message) {
                if (!condition)
                    throw std::runtime_error(message);
            };
            const std::vector<Source> sources{{1, 1, 1, 2}, {2, 1, 1, 3}};
            const std::vector<Intensity> expected{0, 2, 3, 0, 2, 7, 8, 3, 0, 2, 3, 0};
            for (const auto mode : {Mode::single, Mode::mutex}) {
                HeatMap map(4, 3);
                map.build(sources, mode, 2);
                for (std::size_t y = 0; y < 3; ++y)
                    for (std::size_t x = 0; x < 4; ++x)
                        check(map.at(x, y) == expected[y * 4 + x], "Matrix differs");
                check(map.minMax() == std::pair<Intensity, Intensity>{0, 8}, "Wrong min/max");
            }

            HeatMap empty(2, 2);
            empty.build({}, Mode::mutex, 3);
            check(empty.at(1, 1) == 0, "Empty map must be zero");
            HeatMap edge(2, 1);
            edge.build({{-1, 0, 1, 9}}, Mode::single, 1);
            check(edge.at(0, 0) == 9 && edge.at(1, 0) == 0, "Wrong map edge");

            for (const auto& input : std::vector<std::vector<Source>>{
                    {{0, 0, 1, maxIntensity}},
                    {{0, 0, 0, maxIntensity}, {0, 0, 0, 1}}}) {
                bool detected = false;
                try {
                    HeatMap large(1, 1);
                    large.build(input, Mode::mutex, 2);
                } catch (const std::overflow_error&) {
                    detected = true;
                }
                check(detected, "Overflow was not detected");
            }
            std::cout << "CPU tests passed.\n";
            return 0;
        }

        if (argc != 8 && argc != 10)
            throw std::invalid_argument(
                "Usage: heatmap MODE THREADS WIDTH HEIGHT SOURCES MATRIX PPM [X Y]");
        const auto mode = parseMode(argv[1]);
        const auto workers = positiveArgument(argv[2]);
        HeatMap map(positiveArgument(argv[3]), positiveArgument(argv[4]));
        const fs::path sourcesPath = fs::path(argv[5]), matrixPath = fs::path(argv[6]),
                       ppmPath = fs::path(argv[7]);
        const auto samePath = [](const fs::path& first, const fs::path& second) {
            const auto left = fs::weakly_canonical(fs::absolute(first));
            const auto right = fs::weakly_canonical(fs::absolute(second));
            return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL
                || (fs::exists(first) && fs::exists(second) && fs::equivalent(first, second));
        };
        if (samePath(matrixPath, ppmPath) || samePath(sourcesPath, matrixPath) ||
            samePath(sourcesPath, ppmPath))
            throw std::invalid_argument("Use different paths for sources, matrix and PPM");
        const auto sources = readSources(sourcesPath);

        const auto calculationStart = Clock::now();
        map.build(sources, mode, workers);
        const auto calculationEnd = Clock::now();

        const auto [minimum, maximum] = map.minMax();
        if (argc == 10) {
            const auto x = parseNumber<std::size_t>(argv[8]);
            const auto y = parseNumber<std::size_t>(argv[9]);
            std::cout << "Cell (" << x << ", " << y << "): " << map.at(x, y) << '\n';
        }
        map.save(matrixPath, ppmPath, maximum);
        const auto end = Clock::now();
        const auto endWall = WallClock::now();
        printTime(std::cout, "Start: ", startWall);
        printTime(std::cout, "End:   ", endWall);
        std::cout << "Total ms: " << milliseconds(end - start)
                  << "\nCalculation ms: " << milliseconds(calculationEnd - calculationStart)
                  << "\nSources: " << sources.size() << "\nWorkers: "
                  << (mode == Mode::single ? 1 : std::min(workers, sources.size()))
                  << "\nMin: " << minimum << "\nMax: " << maximum << '\n';
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
