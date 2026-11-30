#include "knxgroupobjectcontroller.h"
#include <algorithm>

using namespace knx;

TKnxGroupObjectController::TKnxGroupObjectController(PSender<TTelegram> pSender, std::chrono::milliseconds tickInterval)
    : Sender(std::move(pSender)),
      TickInterval(tickInterval),
      StartupReadPeriod(std::max<uint32_t>(1, StartupReadInterval / tickInterval))
{}

bool TKnxGroupObjectController::AddGroupObject(const object::PGroupObject& groupObject,
                                               const TGroupObjectSettings& settings)
{
    if (groupObject && (GroupObjectList.find(settings.GroupAddress) == GroupObjectList.end())) {
        groupObject->SetKnxSender(settings.GroupAddress, shared_from_this());

        auto pItem = std::make_shared<TGroupObjectListItem>();
        pItem->GroupObject = groupObject;
        pItem->Settings = settings;
        pItem->PollInterval = static_cast<uint32_t>(settings.ReadRequestPollInterval.count() / TickInterval.count());
        pItem->Timeout = static_cast<uint32_t>(settings.ReadResponseTimeout.count() / TickInterval.count());
        pItem->Counter = pItem->PollInterval;

        if (!GroupObjectList.emplace(settings.GroupAddress, pItem).second) {
            return false;
        }

        if (pItem->Settings.FeedbackGroupAddress && *(pItem->Settings.FeedbackGroupAddress) != settings.GroupAddress) {
            return GroupObjectList.emplace(*(pItem->Settings.FeedbackGroupAddress), pItem).second;
        }

        return true;
    }
    return false;
}

bool TKnxGroupObjectController::RemoveGroupObject(const TKnxGroupAddress& address)
{
    auto groupObjectIterator = GroupObjectList.find(address);
    if (groupObjectIterator != GroupObjectList.end()) {
        auto item = groupObjectIterator->second;
        if (item->Settings.FeedbackGroupAddress) {
            GroupObjectList.erase(*(item->Settings.FeedbackGroupAddress));
        }
        GroupObjectList.erase(address);
        return true;
    }

    return false;
}

void TKnxGroupObjectController::Notify(const TKnxEvent& event, const TTelegram& knxTelegram)
{
    if (event == TKnxEvent::KnxdSocketConnected) {
        std::lock_guard<std::mutex> lg(StartupReadMutex);
        StartupReadQueue.clear();
        StartupReadCounter = 0;
        for (auto& itemPair: GroupObjectList) {
            if (itemPair.second->Settings.ReadRequestAfterStart) {
                StartupReadQueue.push_back(itemPair.first);
            }
        }
    }

    for (auto& itemPair: GroupObjectList) {
        auto& item = itemPair.second;
        item->GroupObject->KnxNotifyEvent(event);
    }

    if (knxTelegram.IsGroupAddressed()) {
        TKnxGroupAddress address(knxTelegram.GetReceiverAddress());

        auto groupObjectIterator = GroupObjectList.find(address);
        if (groupObjectIterator != GroupObjectList.end()) {
            auto& item = groupObjectIterator->second;
            auto apci = knxTelegram.Tpdu().GetAPCI();
            if (apci == telegram::TApci::GroupValueResponse) {
                item->StartTimeoutTimer = false;
            }
            item->GroupObject->KnxNotify({address, knxTelegram.Tpdu().GetAPCI(), knxTelegram.Tpdu().GetPayload()});
        }
    }
}

void TKnxGroupObjectController::Send(const object::TGroupObjectTransaction& transaction)
{
    TTelegram knxTelegram{};

    knxTelegram.SetGroupAddressedFlag(true);
    knxTelegram.SetReceiverAddress(transaction.Address.GetEibAddress());
    knxTelegram.Tpdu().SetCommunicationType(telegram::TCommunicationType::UDP);
    knxTelegram.Tpdu().SetAPCI(transaction.Apci);
    knxTelegram.Tpdu().SetPayload(transaction.Payload);

    Sender->Send(knxTelegram);
}

void TKnxGroupObjectController::ProcessStartupReadQueue()
{
    TKnxGroupAddress address;
    {
        std::lock_guard<std::mutex> lg(StartupReadMutex);
        if (StartupReadQueue.empty()) {
            return;
        }
        if (StartupReadCounter > 0) {
            --StartupReadCounter;
            return;
        }
        StartupReadCounter = StartupReadPeriod - 1;
        address = StartupReadQueue.front();
        StartupReadQueue.pop_front();
    }
    Send({address, telegram::TApci::GroupValueRead, {0}});
}

void TKnxGroupObjectController::Notify(const TTickTimerEvent& timerEvent)
{
    if (timerEvent == TTickTimerEvent::TimeIsUp) {
        ProcessStartupReadQueue();

        for (auto& itemPair: GroupObjectList) {
            auto& address = itemPair.first;
            auto& item = itemPair.second;

            if (item->Timeout && item->StartTimeoutTimer) {
                if (item->TimeoutCounter > 0) {
                    --item->TimeoutCounter;
                } else {
                    item->StartTimeoutTimer = false;
                    item->GroupObject->KnxNotifyEvent(TKnxEvent::PollReadTimeoutError);
                }
            }

            if (item->PollInterval) {
                if (item->Counter > 0) {
                    --item->Counter;
                } else {
                    item->Counter = item->PollInterval;
                    Send({address, telegram::TApci::GroupValueRead, {0}});
                    item->StartTimeoutTimer = true;
                    item->TimeoutCounter = item->Timeout;
                }
            }
        }
    }
}
