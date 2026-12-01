#pragma once

#include "MarketData/candle_data_provider.h"

#include <string>

class EquiblesProvider final : public ICandleDataProvider
{
public:
    struct Config
    {
        std::string apiKey;
        std::string baseUrl{"https://api.equibles.com/v1"};
    };

    explicit EquiblesProvider(Config config);

    std::vector<Candle> fetchCandles(const CandleFetchRequest &request) const override;
    std::string providerName() const override { return "Equibles"; }
    std::string describeRequest(const CandleFetchRequest &request) const override;

private:
    Config m_config;
};
