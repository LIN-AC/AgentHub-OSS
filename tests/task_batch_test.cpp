#include "task_batch.hpp"

#include <iostream>
#include <stdexcept>

namespace
{
void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void preserves_input_order()
{
    const std::vector<TaskBatchEntry> batch{
        {"first", {}, {"third", "second", "third"}},
        {"second", {}, {}},
        {"third", {}, {"fourth", "second", "fourth"}},
        {"fourth", {}, {}}
    };
    const TaskBatchDependencies expected{{2, 1}, {}, {3, 1}, {}};
    require(resolve_batch_dependencies(batch) == expected,
            "forward references and duplicate references must keep their first appearance order");
}

void ignores_parent_tasks()
{
    std::vector<TaskBatchEntry> batch{{"a", {}, {}}, {"b", {}, {}}};
    batch[0].task.set_task_id(11);
    batch[0].task.set_parent_task_id(12);
    batch[1].task.set_task_id(12);
    batch[1].task.set_parent_task_id(11);
    const TaskBatchDependencies expected{{}, {}};
    require(resolve_batch_dependencies(batch) == expected, "parent_task_id must not become a dependency");
    require(batch[0].task.get_parent_task_id() == 12 && batch[1].task.get_parent_task_id() == 11,
            "validation must leave task fields unchanged");
}

void rejects_invalid_batches()
{
    require(!resolve_batch_dependencies({}), "an empty batch must be rejected");
    require(!resolve_batch_dependencies({{"", {}, {}}}), "an empty key must be rejected");
    require(!resolve_batch_dependencies({{"a", {}, {}}, {"a", {}, {}}}), "duplicate keys must be rejected");
    require(!resolve_batch_dependencies({{"a", {}, {"missing"}}}), "unknown references must be rejected");
    require(!resolve_batch_dependencies({{"a", {}, {"a"}}}), "self references must be rejected");
    require(!resolve_batch_dependencies({{"root", {}, {}}, {"a", {}, {"b"}}, {"b", {}, {"c"}}, {"c", {}, {"a"}}}),
            "a cycle in a disconnected component must reject the whole batch");
}
} // namespace

int main()
{
    try
    {
        preserves_input_order();
        ignores_parent_tasks();
        rejects_invalid_batches();
        std::cout << "PASS task batch dependency validation\n";
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
