#include "cli_runtime.hpp"

const char *message_intent_name(MessageIntent intent)
{
    switch (intent)
    {
    case MessageIntent::AppendToCurrentTurn:
        return "append-current-turn";
    case MessageIntent::QueueForNextTurn:
        return "queue-next-turn";
    }
    return "unknown-intent";
}

const char *append_outcome_name(AppendOutcome outcome)
{
    switch (outcome)
    {
    case AppendOutcome::Accepted:
        return "accepted";
    case AppendOutcome::Unsupported:
        return "unsupported";
    case AppendOutcome::Rejected:
        return "rejected";
    case AppendOutcome::DeliveryUnknown:
        return "delivery-unknown";
    }
    return "unknown-outcome";
}
