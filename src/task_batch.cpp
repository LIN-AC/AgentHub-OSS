#include "task_batch.hpp"

#include <queue>
#include <unordered_map>
#include <unordered_set>

std::optional<TaskBatchDependencies> resolve_batch_dependencies(const std::vector<TaskBatchEntry> &entries)
{
    if (entries.empty())
        return std::nullopt;

    std::unordered_map<std::string, std::size_t> positions;
    positions.reserve(entries.size());
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        const auto &key = entries[index].key;
        if (key.empty() || !positions.emplace(key, index).second)
            return std::nullopt;
    }

    TaskBatchDependencies dependencies(entries.size());
    std::vector<std::vector<std::size_t>> dependents(entries.size());
    std::vector<std::size_t> remaining(entries.size());
    std::queue<std::size_t> ready;
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        auto &resolved = dependencies[index];
        std::unordered_set<std::size_t> seen;
        for (const auto &key : entries[index].depends_on)
        {
            const auto prerequisite = positions.find(key);
            if (prerequisite == positions.end())
                return std::nullopt;

            const auto position = prerequisite->second;
            if (seen.insert(position).second)
            {
                resolved.push_back(position);
                dependents[position].push_back(index);
            }
        }
        remaining[index] = resolved.size();
        if (remaining[index] == 0)
            ready.push(index);
    }

    // Kahn 只判断是否有环，返回的条目和依赖仍按输入顺序排列。
    std::size_t visited = 0;
    while (!ready.empty())
    {
        const auto index = ready.front();
        ready.pop();
        ++visited;

        for (const auto dependent : dependents[index])
        {
            if (--remaining[dependent] == 0)
                ready.push(dependent);
        }
    }
    if (visited != entries.size())
        return std::nullopt;
    return dependencies;
}
