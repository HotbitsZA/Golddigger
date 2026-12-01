#include "MarketData/equibles_provider.h"

#include "cHTTPClient.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace
{
    std::string upper_alnum_copy(const std::string &value)
    {
        std::string normalized;
        normalized.reserve(value.size());

        for (const unsigned char ch : value)
        {
            if (std::isalnum(ch) != 0)
                normalized += static_cast<char>(std::toupper(ch));
        }

        return normalized;
    }

    std::string equibles_pair(const std::string &instrument)
    {
        const auto normalized = upper_alnum_copy(instrument);
        if (normalized.size() != 6)
            throw std::runtime_error("Equibles provider expects a 6-character FX pair such as XAUUSD.");

        return normalized;
    }

    std::string equibles_interval(CandleTimeframe timeframe)
    {
        switch (timeframe)
        {
        case CandleTimeframe::M15:
            return "15min";
        case CandleTimeframe::H1:
            return "1hour";
        case CandleTimeframe::D1:
            return "1day";
        }

        return "15min";
    }

    std::string format_utc_date(std::uint64_t timestampMs)
    {
        const std::time_t seconds = static_cast<std::time_t>(timestampMs / 1000ULL);
        const auto tm = *std::gmtime(&seconds);

        std::ostringstream out;
        out << std::put_time(&tm, "%Y-%m-%d");
        return out.str();
    }

    std::string format_utc_iso8601(std::uint64_t timestampMs)
    {
        const std::time_t seconds = static_cast<std::time_t>(timestampMs / 1000ULL);
        const auto tm = *std::gmtime(&seconds);

        std::ostringstream out;
        out << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
        return out.str();
    }

    std::uint64_t parse_utc_iso8601_ms(const std::string &timestamp)
    {
        // Supports formats like "2026-11-19T03:15:00+00:00" and "2026-11-19T00:00:00Z".
        std::string normalized = timestamp;
        if (!normalized.empty() && (normalized.back() == 'Z'))
            normalized = normalized.substr(0, normalized.size() - 1) + "+00:00";

        const auto plusPos = normalized.find_last_of('+');
        const auto minusPos = normalized.find_last_of('-');
        const auto tzPos = (plusPos != std::string::npos && plusPos > 10)     ? plusPos
                           : (minusPos != std::string::npos && minusPos > 10) ? minusPos
                                                                              : std::string::npos;

        std::string dateTimePart = normalized;
        int tzSign = 0;
        int tzHours = 0;
        int tzMinutes = 0;
        if (tzPos != std::string::npos)
        {
            dateTimePart = normalized.substr(0, tzPos);
            const auto tzPart = normalized.substr(tzPos);
            if (tzPart.size() >= 6)
            {
                tzSign = (tzPart[0] == '-') ? -1 : 1;
                tzHours = std::stoi(tzPart.substr(1, 2));
                tzMinutes = std::stoi(tzPart.substr(4, 2));
            }
        }

        std::tm tm{};
        std::istringstream input(dateTimePart);
        input >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
        if (input.fail())
            throw std::runtime_error("Failed to parse Equibles timestamp: " + timestamp);

        tm.tm_isdst = 0;
        const auto seconds = timegm(&tm);
        if (seconds < 0)
            throw std::runtime_error("Equibles timestamp conversion failed: " + timestamp);

        std::int64_t epochSeconds = static_cast<std::int64_t>(seconds);
        epochSeconds -= static_cast<std::int64_t>(tzSign) * (tzHours * 3600 + tzMinutes * 60);
        if (epochSeconds < 0)
            throw std::runtime_error("Equibles timestamp is before epoch: " + timestamp);

        return static_cast<std::uint64_t>(epochSeconds) * 1000ULL;
    }

    double read_number(const nlohmann::json &value, const char *field)
    {
        if (!value.contains(field) || value.at(field).is_null())
            throw std::runtime_error(std::string("Equibles candle is missing field: ") + field);

        const auto &fieldValue = value.at(field);
        if (fieldValue.is_number())
            return fieldValue.get<double>();

        if (fieldValue.is_string())
            return std::stod(fieldValue.get<std::string>());

        throw std::runtime_error(std::string("Equibles candle field has unsupported type: ") + field);
    }

    std::string build_url(const EquiblesProvider::Config &config,
                          const CandleFetchRequest &request)
    {
        const auto pair = equibles_pair(request.instrument);

        std::ostringstream url;
        url << config.baseUrl << "/forex/" << pair;

        if (request.timeframe == CandleTimeframe::D1)
        {
            url << "/prices"
                << "?startDate=" << format_utc_date(request.fromTimestampMs)
                << "&endDate=" << format_utc_date((request.toTimestampMs > 0) ? (request.toTimestampMs - 1) : 0)
                << "&limit=500";
        }
        else
        {
            url << "/bars"
                << "?interval=" << equibles_interval(request.timeframe)
                << "&startDate=" << format_utc_date(request.fromTimestampMs)
                << "&endTime=" << format_utc_iso8601(request.toTimestampMs)
                << "&limit=500";
        }

        return url.str();
    }

    std::vector<Candle> parse_response(const std::string &body,
                                       const CandleFetchRequest &request)
    {
        const auto json = nlohmann::json::parse(body);

        if (json.contains("error"))
        {
            const auto &error = json.at("error");
            if (error.is_object() && error.contains("message"))
                throw std::runtime_error("Equibles error: " + error.at("message").get<std::string>());
            throw std::runtime_error("Equibles error: " + error.dump());
        }

        if (!json.contains("candles") || !json.at("candles").is_array())
            throw std::runtime_error("Equibles response does not contain a candles array.");

        std::vector<Candle> candles;
        for (const auto &item : json.at("candles"))
        {
            const auto timestampMs = parse_utc_iso8601_ms(item.at("time").get<std::string>());
            if ((timestampMs < request.fromTimestampMs) || (timestampMs >= request.toTimestampMs))
                continue;

            candles.push_back(Candle{
                timestampMs,
                read_number(item, "open"),
                read_number(item, "high"),
                read_number(item, "low"),
                read_number(item, "close"),
                item.contains("volume") && !item.at("volume").is_null() ? read_number(item, "volume") : 0.0});
        }

        std::sort(candles.begin(), candles.end(),
                  [](const Candle &lhs, const Candle &rhs)
                  {
                      return lhs.timestamp < rhs.timestamp;
                  });

        return candles;
    }
}

EquiblesProvider::EquiblesProvider(Config config)
    : m_config(std::move(config))
{
}

std::string EquiblesProvider::describeRequest(const CandleFetchRequest &request) const
{
    return build_url(m_config, request);
}

std::vector<Candle> EquiblesProvider::fetchCandles(const CandleFetchRequest &request) const
{
    if (m_config.apiKey.empty())
        throw std::runtime_error("Equibles provider requires an API key.");

    cHTTPClient client;
    cHTTPClient::st_Request httpRequest;
    httpRequest.url = build_url(m_config, request);
    httpRequest.accept = "application/json";
    httpRequest.userAgent = "Golddigger/EquiblesProvider";
    httpRequest.headers.push_back({"Authorization", "Bearer " + m_config.apiKey});

    const auto response = client.perform(httpRequest);
    if (!response.ok())
    {
        std::ostringstream error;
        error << "Equibles HTTP request failed with status " << response.statusCode;
        if (!response.errorMessage.empty())
            error << ": " << response.errorMessage;
        if (!response.body.empty())
            error << ": " << response.body;
        throw std::runtime_error(error.str());
    }

    return parse_response(response.body, request);
}
