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

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/stream_file.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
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

namespace asio = boost::asio;

struct FileResult {
    fs::path relative;
    std::size_t startOrder;
    std::uint64_t bytes;
    std::string error;
    std::string verificationError;
};

std::string utf8(const fs::path& path)
{
    const auto text = path.generic_u8string();
    return {text.begin(), text.end()};
}

std::string errorText(const char* message)
{
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, message, -1, nullptr, 0) != 0)
        return message;

    const int size = MultiByteToWideChar(CP_ACP, 0, message, -1, nullptr, 0);
    if (size == 0)
        return "Cannot decode error message";
    std::wstring wide(size, L'\0');
    MultiByteToWideChar(CP_ACP, 0, message, -1, wide.data(), size);

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), size,
                                          nullptr, 0, nullptr, nullptr);
    if (bytes == 0)
        return "Cannot encode error message";
    std::string result(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), size, result.data(), bytes, nullptr, nullptr);
    result.pop_back();
    return result;
}

bool sameName(const fs::path& a, const fs::path& b)
{
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool inside(const fs::path& path, const fs::path& parent)
{
    auto part = path.begin();
    for (const auto& parentPart : parent) {
        if (part == path.end() || !sameName(*part, parentPart))
            return false;
        ++part;
    }
    return true;
}

bool isLink(const fs::path& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

void checkOutputFile(const fs::path& path)
{
    if (isLink(path) ||
        (fs::exists(path) && (!fs::is_regular_file(path) || fs::hard_link_count(path) > 1)))
        throw std::runtime_error("Unsafe output file: " + utf8(path));
}

class FileCopier {
public:
    FileCopier(fs::path source, fs::path target, std::size_t block)
        : source_(std::move(source)), target_(std::move(target)), block_(block) {}

    void scan()
    {
        scanDirectory({});
        std::sort(files_.begin(), files_.end());
    }

    void checkReport(const fs::path& report) const
    {
        if (inside(report, source_) || inside(target_, report))
            throw std::invalid_argument("Report conflicts with the source or target directory");
        for (const auto& file : files_)
            if (inside(report, target_ / file))
                throw std::invalid_argument("Report conflicts with a copied file");
        for (const auto& directory : directories_)
            if (inside(target_ / directory, report))
                throw std::invalid_argument("Report conflicts with a copied directory");
    }

    void prepareDirectories()
    {
        fs::create_directories(target_);
        for (const auto& dir : directories_) {
            try {
                ensureTargetDirectory(dir);
            } catch (const std::exception& error) {
                issues_.push_back("Directory error: " + utf8(dir) + " | " + errorText(error.what()));
                ++scanErrors_;
            }
        }
        results_.reserve(files_.size());
    }

    void copySync()
    {
        for (std::size_t i = 0; i < files_.size(); ++i) {
            FileResult result{files_[i], i + 1, 0, {}, {}};
            try {
                const auto output = prepareOutput(result.relative);
                std::vector<char> buffer(block_);
                std::ifstream input(source_ / result.relative, std::ios::binary);
                if (!input)
                    throw std::runtime_error("Cannot open source for reading");
                std::ofstream out(output, std::ios::binary);
                if (!out)
                    throw std::runtime_error("Cannot open target for writing");

                while (readBlock(input, buffer) != 0) {
                    const auto count = input.gcount();
                    out.write(buffer.data(), count);
                    if (!out)
                        throw std::runtime_error("Write failed");
                    result.bytes += static_cast<std::uint64_t>(count);
                }
                out.close();
                if (!out)
                    throw std::runtime_error("Closing target after writing failed");
            } catch (const std::exception& error) {
                result.error = errorText(error.what());
            }
            results_.push_back(std::move(result));
        }
    }

    void copyAsync(std::size_t limit)
    {
        asio::io_context context;
        std::size_t next = 0;
        for (std::size_t i = 0; i < std::min(limit, files_.size()); ++i) {
            asio::co_spawn(context, copyWorker(next), [](std::exception_ptr error) {
                if (error)
                    std::rethrow_exception(error);
            });
        }
        context.run();
    }

    void verify()
    {
        for (auto& result : results_) {
            if (!result.error.empty())
                continue;
            try {
                std::ifstream source(source_ / result.relative, std::ios::binary);
                std::ifstream target(target_ / result.relative, std::ios::binary);
                if (!source || !target)
                    throw std::runtime_error("Cannot open file for byte comparison");
                std::vector<char> a(block_), b(block_);
                std::uint64_t checked = 0;
                for (;;) {
                    const auto count = readBlock(source, a);
                    if (count != readBlock(target, b) ||
                        !std::equal(a.begin(), a.begin() + count, b.begin()))
                        throw std::runtime_error("Source and target bytes differ");
                    if (count == 0)
                        break;
                    checked += static_cast<std::uint64_t>(count);
                }
                if (checked != result.bytes)
                    throw std::runtime_error("File size changed after copying");
            } catch (const std::exception& error) {
                result.verificationError = errorText(error.what());
            }
        }
    }

    std::size_t printResults(std::ostream& out) const
    {
        std::size_t errors = 0;
        out << "finish  start  bytes  copy  verification  path\n";
        for (std::size_t i = 0; i < results_.size(); ++i) {
            const auto& result = results_[i];
            out << i + 1 << ' ' << result.startOrder << ' ' << result.bytes << ' '
                << (result.error.empty() ? "OK" : "ERROR") << ' '
                << (!result.error.empty() ? "SKIP" : result.verificationError.empty() ? "OK" : "ERROR")
                << ' '
                << std::quoted(utf8(result.relative));
            if (!result.error.empty() || !result.verificationError.empty()) {
                out << " | " << (result.error.empty() ? result.verificationError : result.error);
                ++errors;
            }
            out << '\n';
        }
        for (const auto& issue : issues_)
            out << issue << '\n';
        out << "Files: " << results_.size() << "  OK: " << results_.size() - errors
            << "  File errors: " << errors << "  Scan/directory errors: " << scanErrors_ << '\n';
        return errors + scanErrors_;
    }

private:
    void scanDirectory(const fs::path& relative)
    {
        std::error_code error;
        fs::directory_iterator item(source_ / relative, error), end;
        while (!error && item != end) {
            const auto path = item->path();
            const auto child = relative / path.filename();
            std::error_code statusError;
            const auto status = item->symlink_status(statusError);
            if (statusError) {
                issues_.push_back("Scan error: " + utf8(child) + " | " + errorText(statusError.message().c_str()));
                ++scanErrors_;
            } else if (fs::is_symlink(status) || isLink(path)) {
                issues_.push_back("Skipped link: " + utf8(child));
            } else if (fs::is_directory(status)) {
                directories_.push_back(child);
                scanDirectory(child);
            } else if (fs::is_regular_file(status)) {
                files_.push_back(child);
            }
            item.increment(error);
        }
        if (error) {
            issues_.push_back("Scan error: " + utf8(relative) + " | " + errorText(error.message().c_str()));
            ++scanErrors_;
        }
    }

    void ensureTargetDirectory(const fs::path& relative) const
    {
        fs::path directory = target_;
        if (isLink(directory))
            throw std::runtime_error("Link in target path: " + utf8(directory));
        for (const auto& part : relative) {
            directory /= part;
            if (inside(directory, source_))
                throw std::runtime_error("Target directory overlaps the source directory");
            if (isLink(directory))
                throw std::runtime_error("Link in target path: " + utf8(directory));
            fs::create_directory(directory);
        }
    }

    fs::path prepareOutput(const fs::path& relative) const
    {
        ensureTargetDirectory(relative.parent_path());
        const auto output = target_ / relative;
        if (inside(output, source_))
            throw std::runtime_error("Target file conflicts with the source directory");
        checkOutputFile(output);
        return output;
    }

    std::streamsize readBlock(std::ifstream& input, std::vector<char>& buffer)
    {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        if (input.bad() || (input.fail() && !input.eof()))
            throw std::runtime_error("Read failed");
        return input.gcount();
    }

    void openAsync(asio::stream_file& file, const fs::path& path, bool write)
    {
        const HANDLE handle = CreateFileW(
            path.c_str(), write ? GENERIC_WRITE : GENERIC_READ, write ? 0 : FILE_SHARE_READ,
            nullptr, write ? CREATE_ALWAYS : OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                    write ? "Opening target" : "Opening source");

        boost::system::error_code error;
        file.assign(handle, error);
        if (error) {
            CloseHandle(handle);
            throw boost::system::system_error(error, "Registering file with Asio");
        }
    }

    asio::awaitable<void> copyOneAsync(FileResult& result)
    {
        const auto executor = co_await asio::this_coro::executor;
        const auto output = prepareOutput(result.relative);
        std::vector<char> buffer(block_);
        asio::stream_file input(executor), out(executor);
        openAsync(input, source_ / result.relative, false);
        openAsync(out, output, true);

        for (;;) {
            boost::system::error_code error;
            const auto count = co_await input.async_read_some(
                asio::buffer(buffer), asio::redirect_error(asio::use_awaitable, error));
            if (error == asio::error::eof)
                break;
            if (error)
                throw boost::system::system_error(error, "Reading block");
            if (count == 0)
                break;

            const auto written = co_await asio::async_write(
                out, asio::buffer(buffer.data(), count),
                asio::redirect_error(asio::use_awaitable, error));
            result.bytes += written;
            if (error)
                throw boost::system::system_error(error, "Writing block");
        }
        out.close();
    }

    asio::awaitable<void> copyWorker(std::size_t& next)
    {
        while (next < files_.size()) {
            const std::size_t i = next++;
            FileResult result{files_[i], i + 1, 0, {}, {}};
            try {
                co_await copyOneAsync(result);
            } catch (const std::exception& error) {
                result.error = errorText(error.what());
            }
            results_.push_back(std::move(result));
        }
    }

    fs::path source_;
    fs::path target_;
    std::size_t block_;
    std::size_t scanErrors_ = 0;
    std::vector<fs::path> directories_;
    std::vector<fs::path> files_;
    std::vector<FileResult> results_;
    std::vector<std::string> issues_;
};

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
            const auto folder = fs::temp_directory_path() /
                ("oop-copy-test-" + std::to_string(Clock::now().time_since_epoch().count()));
            check(fs::create_directory(folder), "Cannot create test folder");
            try {
                const auto source = folder / "source";
                fs::create_directories(source / "nested" / "empty");
                const std::string bytes{"a\0bcdefgh", 9};
                {
                    std::ofstream out(source / "nested" / "data.bin", std::ios::binary);
                    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    std::ofstream(source / "zero.bin", std::ios::binary);
                }

                for (const bool async : {false, true}) {
                    const auto target = folder / (async ? "async" : "sync");
                    FileCopier copier(source, target, 4);
                    copier.scan();
                    copier.prepareDirectories();
                    if (async)
                        copier.copyAsync(2);
                    else
                        copier.copySync();
                    copier.verify();
                    std::ostringstream report;
                    check(copier.printResults(report) == 0, "Copy or verification failed");
                    std::ifstream input(target / "nested" / "data.bin", std::ios::binary);
                    const std::string copied((std::istreambuf_iterator<char>(input)), {});
                    check(bytes == copied, "Binary file differs");
                    check(fs::file_size(target / "zero.bin") == 0, "Empty file differs");
                    check(fs::is_directory(target / "nested" / "empty"), "Missing empty folder");
                }

                const auto target = folder / "conflict";
                fs::create_directories(target / "zero.bin");
                FileCopier copier(source, target, 4);
                copier.scan();
                copier.prepareDirectories();
                copier.copyAsync(2);
                copier.verify();
                std::ostringstream report;
                check(copier.printResults(report) == 1, "Expected exactly one file error");
                check(fs::file_size(target / "nested" / "data.bin") == bytes.size(),
                      "File error interrupted another copy");
            } catch (...) {
                std::error_code ignored;
                fs::remove_all(folder, ignored);
                throw;
            }
            fs::remove_all(folder);
            std::cout << "I/O tests passed.\n";
            return 0;
        }

        if (argc != 7)
            throw std::invalid_argument("Usage: copyfiles sync|async SOURCE TARGET BLOCK LIMIT REPORT");
        const std::string_view mode = argv[1];
        if (mode != "sync" && mode != "async")
            throw std::invalid_argument("Mode must be sync or async");

        const auto source = fs::canonical(fs::path(argv[2]));
        const auto target = fs::weakly_canonical(fs::absolute(argv[3]));
        const auto report = fs::weakly_canonical(fs::absolute(argv[6]));
        if (!fs::is_directory(source) || inside(target, source))
            throw std::invalid_argument("Choose separate source and target directory trees");
        const auto block = positiveArgument(argv[4]);
        const auto limit = positiveArgument(argv[5]);
        if (block > std::numeric_limits<DWORD>::max())
            throw std::invalid_argument("Block size exceeds the Windows I/O limit");

        FileCopier copier(source, target, block);
        copier.scan();
        copier.checkReport(report);
        checkOutputFile(report);
        copier.prepareDirectories();

        const auto copyStart = Clock::now();
        if (mode == "sync")
            copier.copySync();
        else
            copier.copyAsync(limit);
        const auto copyEnd = Clock::now();
        copier.verify();
        const auto verifyEnd = Clock::now();

        std::ofstream log(report, std::ios::binary);
        log.exceptions(std::ios::failbit | std::ios::badbit);
        printTime(log, "Start: ", startWall);
        log << "Copy ms: " << milliseconds(copyEnd - copyStart)
            << "\nVerify ms: " << milliseconds(verifyEnd - copyEnd)
            << "\nMode: " << (mode == "sync" ? "sync" : "async")
            << "\nBlock bytes: " << block << "\nConcurrency limit: "
            << (mode == "sync" ? 1 : limit) << '\n';
        const auto errors = copier.printResults(log);
        log.flush();

        const auto end = Clock::now();
        const auto endWall = WallClock::now();
        printTime(log, "End:   ", endWall);
        log << "Total ms: " << milliseconds(end - start) << '\n';
        log.close();

        printTime(std::cout, "Start: ", startWall);
        printTime(std::cout, "End:   ", endWall);
        std::cout << "Total ms: " << milliseconds(end - start)
                  << "\nCopy ms: " << milliseconds(copyEnd - copyStart)
                  << "\nErrors: " << errors << "\nReport: " << utf8(report) << '\n';
        return errors == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "Error: " << errorText(error.what()) << '\n';
        return 1;
    }
}
