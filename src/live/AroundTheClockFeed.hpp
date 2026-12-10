#pragma once

#include <memory>
#include "../alpaca/OvernightQuoteBars.hpp"
#include "../data_access/BarFeed.hpp"

/**
 * AroundTheClockFeed
 *
 * The 23/5 trader's bars: the usual feed (Alpaca's IEX stream: regular hours, and IEX's own early and late hours)
 * plus OvernightQuoteBars for 20:00 to 04:00, both handed to the same onBar. History and the connection's health
 * are the usual feed's.
 */
class AroundTheClockFeed : public BarFeed
{
    public:
        AroundTheClockFeed(std::unique_ptr<BarFeed> day, std::unique_ptr<OvernightQuoteBars> night)
            : day(std::move(day)), night(std::move(night)) {}

        std::vector<MarketCondition> history(const std::string& ticker, int count) override
        {
            return day->history(ticker, count);
        }

        void start(BarHandler onBar, std::function<void()> onFinished) override
        {
            night->start(onBar);
            day->start(onBar, onFinished);
        }

        void stop() override
        {
            day->stop();
            night->stop();
        }

        bool isConnected() const override { return day->isConnected(); }

        std::string describe() const override { return day->describe() + "; " + night->describe(); }

    private:
        std::unique_ptr<BarFeed> day;
        std::unique_ptr<OvernightQuoteBars> night;
};
