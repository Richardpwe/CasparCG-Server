#include <boost/test/unit_test.hpp>

#include <modules/ograf/runtime/action_dispatcher.h>
#include <modules/ograf/runtime/graphic_runtime.h>
#include <modules/ograf/manifest/schema_validator.h>

#include <boost/json/object.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <vector>

using namespace std::chrono_literals;

namespace {

std::shared_ptr<caspar::ograf::manifest> test_manifest()
{
    auto graphic                = std::make_shared<caspar::ograf::manifest>();
    graphic->id                 = "test.graphic";
    graphic->supports_real_time = true;
    graphic->raw = {
        {"schema",
         {
             {"type", "object"},
             {"properties", {{"name", {{"type", "string"}}}}},
             {"required", {"name"}},
             {"additionalProperties", false},
         }},
    };
    graphic->data_schema = caspar::ograf::v1_schema_validator().compile(graphic->raw.at("schema"));
    graphic->custom_actions.push_back(
        {"accent", "Accent", caspar::ograf::v1_schema_validator().compile({
            {"type", "object"},
            {"properties", {{"color", {{"type", "string"}}}}},
            {"required", {"color"}},
            {"additionalProperties", false},
        })});
    return graphic;
}

boost::json::value successful_response(const boost::json::object& request)
{
    if (request.at("operation") == "playAction") {
        return {{"statusCode", 200}, {"statusMessage", "played"}, {"currentStep", 0}, {"presentationSequence", 1}};
    }
    if (request.at("operation") == "stopAction") {
        return {{"statusCode", 200}, {"presentationSequence", 1}};
    }
    if (request.at("operation") == "rollback") {
        return {{"statusCode", 200}, {"result", {{"state", "pending"}}}};
    }
    return {{"statusCode", 200}};
}

} // namespace

BOOST_AUTO_TEST_CASE(runtime_loads_and_plays_after_load_resolves)
{
    std::vector<std::string> operations;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) {
            operations.emplace_back(request.at("operation").as_string().c_str());
            return successful_response(request);
        },
        30s,
        5s);

    const auto result = runtime.load(
        test_manifest(), "file:///graphic/main.mjs", {{"name", "Ada"}}, {{"frameRate", 50}}, 7, true,
        [&] { operations.emplace_back("accept"); return true; });

    BOOST_REQUIRE_EQUAL(operations.size(), 4);
    BOOST_TEST(operations[0] == "prepare");
    BOOST_TEST(operations[1] == "commit");
    BOOST_TEST(operations[2] == "accept");
    BOOST_TEST(operations[3] == "playAction");
    BOOST_TEST(result.current_step.value() == 0);
    BOOST_TEST(!result.graphic_instance_id.empty());

    const auto instance = runtime.find_by_cg_layer(7);
    BOOST_REQUIRE(instance);
    BOOST_TEST(instance->id == result.graphic_instance_id);
    BOOST_TEST(instance->current_step.value() == 0);
}

BOOST_AUTO_TEST_CASE(runtime_applies_only_the_confirmed_dispose_to_the_matching_instance)
{
    std::string token;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            if (request.at("operation") == "dispose") {
                const std::string request_token = request.at("params").as_object().at("disposeToken").as_string().c_str();
                if (!token.empty()) BOOST_TEST(request_token == token);
                token = request_token;
                throw caspar::ograf::bridge_timeout("Dispose reply missed the deadline");
            }
            return successful_response(request);
        }, 30s, 5s);

    const auto graphic = test_manifest();
    const auto first = runtime.load(graphic, "file:///graphic/main.mjs", {{"name", "Ada"}}, {}, 6, false);
    const auto second = runtime.load(graphic, "file:///graphic/main.mjs", {{"name", "Grace"}}, {}, 7, false);
    BOOST_CHECK_THROW(runtime.dispose(first.graphic_instance_id), caspar::ograf::bridge_timeout);
    BOOST_CHECK_THROW(runtime.dispose(first.graphic_instance_id, true), caspar::ograf::bridge_timeout);
    BOOST_TEST(runtime.list().size() == 2u);
    BOOST_REQUIRE(!token.empty());
    BOOST_TEST(!runtime.confirm_disposed(first.graphic_instance_id, "wrong-token"));
    BOOST_TEST(!runtime.confirm_disposed(second.graphic_instance_id, token));
    BOOST_TEST(runtime.confirm_disposed(first.graphic_instance_id, token));
    BOOST_TEST(!runtime.confirm_disposed(first.graphic_instance_id, token));
    BOOST_TEST(!runtime.find_by_cg_layer(6).has_value());
    BOOST_TEST(runtime.find(second.graphic_instance_id).has_value());
}

BOOST_AUTO_TEST_CASE(runtime_keeps_instance_after_action_timeout)
{
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            if (request.at("operation") == "playAction") {
                throw caspar::ograf::bridge_timeout("timed out");
            }
            BOOST_CHECK(request.at("operation") != "present");
            return successful_response(request);
        },
        30s,
        5s);

    const auto loaded =
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Ada"}}, {}, {}, false);

    BOOST_CHECK_THROW(runtime.play(loaded.graphic_instance_id, {{"delta", 1}}), caspar::ograf::bridge_timeout);
    BOOST_TEST(runtime.find(loaded.graphic_instance_id).has_value());
}

BOOST_AUTO_TEST_CASE(runtime_applies_only_the_latest_successful_presentation_to_the_cached_step)
{
    for (const std::string later_action : {"play", "reversed-delivery", "stop", "rejected-play", "dispose", "rejected-dispose"}) {
        BOOST_TEST_CONTEXT(later_action) {
            std::promise<void>             first_started;
            std::promise<void>             finish_first;
            const auto                     gate = finish_first.get_future();
            std::atomic<std::uint64_t>     host_admissions{0};
            caspar::ograf::graphic_runtime runtime(
                [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
                    if (request.at("operation") == "playAction" && request.at("params").as_object().at("goto") == 1) {
                        // Pause before host admission in the delivery case, after it in the completion cases.
                        auto sequence = later_action == "reversed-delivery" ? 0 : ++host_admissions;
                        first_started.set_value();
                        if (gate.wait_for(2s) != std::future_status::ready) throw std::runtime_error("Play stalled");
                        if (!sequence) sequence = ++host_admissions;
                        return {{"statusCode", 200}, {"currentStep", 1}, {"presentationSequence", sequence}};
                    }
                    if (request.at("operation") == "playAction" || request.at("operation") == "stopAction") {
                        return {{"statusCode", later_action == "rejected-play" ? 409 : 200}, {"currentStep", 2},
                                {"presentationSequence", ++host_admissions}};
                    }
                    if (request.at("operation") == "dispose" && later_action == "rejected-dispose") {
                        return {{"statusCode", 503}};
                    }
                    return successful_response(request);
                }, 3s, 2s);
            const auto id = runtime.load(test_manifest(), "file:///test.mjs", {{"name", "Ada"}}, {}, {}, false)
                                .graphic_instance_id;
            auto first = std::async(std::launch::async, [&] { return runtime.play(id, {{"goto", 1}}); });
            BOOST_REQUIRE(first_started.get_future().wait_for(2s) == std::future_status::ready);
            if (later_action == "dispose" || later_action == "rejected-dispose") {
                BOOST_TEST(runtime.dispose(id, true).status_code == (later_action == "dispose" ? 200 : 503));
            } else {
                const auto second = later_action == "stop" ? runtime.stop(id, {}) : runtime.play(id, {{"goto", 2}});
                BOOST_TEST(!second.to_json().contains("presentationSequence"));
                BOOST_TEST(second.status_code == (later_action == "rejected-play" ? 409 : 200));
            }
            finish_first.set_value();
            BOOST_TEST(first.get().current_step.value() == 1);
            const auto instance = runtime.find(id);
            if (later_action == "dispose") {
                BOOST_TEST(!instance.has_value());
            } else {
                BOOST_REQUIRE(instance);
                if (later_action == "stop" || later_action == "rejected-dispose") {
                    BOOST_TEST(!instance->current_step.has_value());
                } else {
                    BOOST_TEST(instance->current_step.value() == (later_action == "play" ? 2 : 1));
                }
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(runtime_sends_a_deadline_for_live_play)
{
    bool reject = true;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            if (request.at("operation") == "playAction") {
                BOOST_TEST(request.at("actionDeadline").as_int64() > 0);
                if (reject) return {{"statusCode", 409}};
            }
            BOOST_CHECK(request.at("operation") != "present");
            return successful_response(request);
        }, 30s, 5s);
    const auto loaded = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Ada"}}, {}, {}, false);

    BOOST_TEST(runtime.play(loaded.graphic_instance_id, {}).status_code == 409);
    reject = false;
    BOOST_TEST(runtime.play(loaded.graphic_instance_id, {}).status_code == 200);
    BOOST_TEST(runtime.play(loaded.graphic_instance_id, {}).status_code == 200);
}

BOOST_AUTO_TEST_CASE(runtime_retirement_releases_inventory_before_host_resources)
{
    const auto original = test_manifest();
    const auto replacement = test_manifest();
    auto snapshot = std::make_shared<int>(0);
    const std::weak_ptr<int> observed_snapshot = snapshot;
    std::shared_ptr<const void> host_snapshot;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) {
            if (request.at("operation") == "retire") {
                BOOST_TEST(original->lifetime->live_instances == 0u);
                BOOST_TEST(replacement->lifetime->live_instances == 1u);
                BOOST_TEST(!observed_snapshot.expired());
            }
            return successful_response(request);
        },
        5s, 2s,
        [&](const auto&, const auto& graphic, const auto& resource) {
            if (graphic == original) host_snapshot = resource;
        });
    const auto old_id = runtime.load(original, "file:///old.mjs", {{"name", "Old"}}, {}, 7, false, {}, snapshot)
                            .graphic_instance_id;
    snapshot.reset();
    const auto next = runtime.load(replacement, "file:///next.mjs", {{"name", "Next"}}, {}, 7, false);
    BOOST_TEST(!runtime.find(old_id).has_value());
    BOOST_TEST(!observed_snapshot.expired());
    BOOST_TEST(runtime.find(next.graphic_instance_id).has_value());
    host_snapshot.reset();
    BOOST_TEST(observed_snapshot.expired());
    BOOST_TEST(original->lifetime->live_instances == 0u);
    BOOST_TEST(replacement->lifetime->live_instances == 1u);
}

BOOST_AUTO_TEST_CASE(runtime_late_dispose_decrements_only_the_matching_generation_once)
{
    const auto original = test_manifest();
    const auto replacement = test_manifest();
    std::string token;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            if (request.at("operation") == "dispose") {
                token = request.at("params").as_object().at("disposeToken").as_string().c_str();
                throw caspar::ograf::bridge_timeout("Dispose reply missed the deadline");
            }
            return successful_response(request);
        }, 30s, 5s);
    const auto first = runtime.load(original, "file:///graphic/main.mjs", {{"name", "Old"}}, {}, 1, false);
    runtime.load(replacement, "file:///graphic/main.mjs", {{"name", "New"}}, {}, 2, false);
    BOOST_CHECK_THROW(runtime.dispose(first.graphic_instance_id), caspar::ograf::bridge_timeout);
    BOOST_TEST(original->lifetime->live_instances.load() == 1u);
    BOOST_TEST(runtime.confirm_disposed(first.graphic_instance_id, token));
    BOOST_TEST(!runtime.confirm_disposed(first.graphic_instance_id, token));
    BOOST_TEST(original->lifetime->live_instances.load() == 0u);
    BOOST_TEST(replacement->lifetime->live_instances.load() == 1u);
}

BOOST_AUTO_TEST_CASE(runtime_tracks_live_instances_until_disposal_or_target_shutdown)
{
    const auto graphic = test_manifest();
    {
        caspar::ograf::graphic_runtime runtime(
            [](boost::json::object request, std::chrono::milliseconds) { return successful_response(request); },
            30s, 5s);
        const auto first = runtime.load(graphic, "file:///graphic/main.mjs", {{"name", "Ada"}}, {}, {}, false);
        runtime.load(graphic, "file:///graphic/main.mjs", {{"name", "Grace"}}, {}, {}, false);
        BOOST_TEST(graphic->lifetime->live_instances.load() == 2U);
        runtime.dispose(first.graphic_instance_id);
        BOOST_TEST(graphic->lifetime->live_instances.load() == 1U);
    }
    BOOST_TEST(graphic->lifetime->live_instances.load() == 0U);
}

BOOST_AUTO_TEST_CASE(runtime_discards_failed_load)
{
    std::vector<std::string> operations;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            const std::string operation = request.at("operation").as_string().c_str();
            operations.push_back(operation);
            if (operation == "prepare") {
                throw caspar::ograf::bridge_timeout("timed out");
            }
            return successful_response(request);
        },
        30s,
        5s);

    BOOST_CHECK_THROW(
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Ada"}}, {}, {}, false),
        caspar::ograf::bridge_timeout);
    BOOST_REQUIRE_EQUAL(operations.size(), 2);
    BOOST_TEST(operations[0] == "prepare");
    BOOST_TEST(operations[1] == "discard");
    BOOST_TEST(runtime.list().empty());
}

BOOST_AUTO_TEST_CASE(runtime_retires_previous_instance_on_same_cg_layer)
{
    std::vector<std::string> operations;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) {
            operations.emplace_back(request.at("operation").as_string().c_str());
            return successful_response(request);
        },
        30s,
        5s);

    const auto first =
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "One"}}, {}, 12, false);
    const auto second =
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Two"}}, {}, 12, false);

    BOOST_TEST(first.graphic_instance_id != second.graphic_instance_id);
    BOOST_REQUIRE_EQUAL(operations.size(), 6);
    BOOST_TEST(operations[0] == "prepare");
    BOOST_TEST(operations[1] == "commit");
    BOOST_TEST(operations[2] == "prepare");
    BOOST_TEST(operations[3] == "commit");
    BOOST_TEST(operations[4] == "present");
    BOOST_TEST(operations[5] == "retire");
    BOOST_TEST(!runtime.find(first.graphic_instance_id).has_value());
    BOOST_TEST(runtime.find(second.graphic_instance_id).has_value());
}

BOOST_AUTO_TEST_CASE(runtime_retries_only_the_old_uuid_after_losing_retirement_acknowledgement)
{
    for (const bool second_attempt_succeeds : {true, false}) {
        std::vector<std::string> retired_ids;
        caspar::ograf::graphic_runtime* runtime_under_test = nullptr;
        caspar::ograf::graphic_runtime runtime(
            [&](boost::json::object request, const std::chrono::milliseconds timeout) -> boost::json::value {
                if (request.at("operation") == "retire") {
                    retired_ids.emplace_back(request.at("graphicInstanceId").as_string().c_str());
                    BOOST_TEST(request.at("params").as_object().at("disposeTimeoutMs").as_int64() == 5000);
                    BOOST_CHECK(timeout < 5s);
                    BOOST_TEST(!runtime_under_test->find(retired_ids.back()).has_value());
                    BOOST_TEST(runtime_under_test->list().size() == 1u);
                    if (retired_ids.size() == 1u || !second_attempt_succeeds) {
                        throw caspar::ograf::bridge_timeout("Retirement acknowledgement lost");
                    }
                }
                return successful_response(request);
            }, 30s, 5s);
        runtime_under_test = &runtime;

        const auto first = runtime.load(test_manifest(), "file:///a.mjs", {{"name", "A"}}, {}, 7, false);
        const auto second = runtime.load(test_manifest(), "file:///b.mjs", {{"name", "B"}}, {}, 7, true);
        BOOST_REQUIRE_EQUAL(retired_ids.size(), 2u);
        BOOST_TEST(retired_ids.front() == first.graphic_instance_id);
        BOOST_TEST(retired_ids.back() == first.graphic_instance_id);
        BOOST_TEST(second.status_code == 200);
        const auto current = runtime.find_by_cg_layer(7);
        BOOST_REQUIRE(current);
        BOOST_TEST(current->id == second.graphic_instance_id);
        BOOST_TEST(runtime.stop(current->id, {}).status_code == 200);
    }
}

BOOST_AUTO_TEST_CASE(runtime_replaces_a_cg_layer_while_its_previous_instance_is_disposing)
{
    for (const std::string order : {"dispose first", "play first", "play rejected", "play timed out"}) {
        BOOST_TEST_CONTEXT(order) {
            std::promise<void> disposing, playing, cleaning_up, release_dispose, release_play;
            auto cleanup_started = cleaning_up.get_future();
            auto dispose_gate = release_dispose.get_future().share();
            auto play_gate = release_play.get_future();
            std::string old_id, new_id;
            std::vector<std::string> new_operations;
            caspar::ograf::graphic_runtime runtime(
                [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
                    const auto id = request.at("graphicInstanceId").as_string().c_str();
                    const std::string operation = request.at("operation").as_string().c_str();
                    if (operation == "dispose" && id == old_id) {
                        disposing.set_value();
                        if (dispose_gate.wait_for(5s) != std::future_status::ready)
                            throw std::runtime_error("Previous Dispose stalled");
                    } else if (operation == "retire" && id == old_id) {
                        // Retirement is acknowledged while the host joins the previous Dispose.
                        cleaning_up.set_value();
                    } else if (!old_id.empty() && id != old_id) {
                        new_operations.push_back(operation);
                        if (operation == "playAction") {
                            new_id = id;
                            playing.set_value();
                            if (play_gate.wait_for(5s) != std::future_status::ready)
                                throw std::runtime_error("Replacement Play stalled");
                            if (order == "play rejected") return {{"statusCode", 422}};
                            if (order == "play timed out") throw caspar::ograf::bridge_timeout("Play timed out");
                        }
                    }
                    return successful_response(request);
                }, 5s, 5s);

            const auto original = test_manifest();
            const auto replacement = order == "play first" ? original : test_manifest();
            old_id = runtime.load(original, "file:///a.mjs", {{"name", "A"}}, {}, 7, false).graphic_instance_id;
            auto removed = std::async(std::launch::async, [&] { return runtime.dispose(old_id); });
            BOOST_REQUIRE(disposing.get_future().wait_for(3s) == std::future_status::ready);
            auto loaded = std::async(std::launch::async, [&] {
                return runtime.load(replacement, "file:///b.mjs", {{"name", "B"}}, {}, 7, true);
            });
            BOOST_REQUIRE(playing.get_future().wait_for(3s) == std::future_status::ready);
            if (order == "play first") {
                release_play.set_value();
                BOOST_REQUIRE(cleanup_started.wait_for(3s) == std::future_status::ready);
                BOOST_REQUIRE(loaded.wait_for(3s) == std::future_status::ready);
                BOOST_CHECK(!runtime.find(old_id));
                BOOST_REQUIRE(runtime.find_by_cg_layer(7));
                BOOST_TEST(runtime.find_by_cg_layer(7)->id == new_id);
            }
            release_dispose.set_value();
            BOOST_REQUIRE_EQUAL(removed.get().status_code, 200);
            BOOST_CHECK(!runtime.find(old_id));
            if (order != "play first") release_play.set_value();

            const bool success = order == "play first" || order == "dispose first";
            if (order == "play timed out") {
                BOOST_CHECK_THROW(loaded.get(), caspar::ograf::bridge_timeout);
            } else {
                const auto result = loaded.get();
                BOOST_TEST(result.status_code == (success ? 200 : 422));
                BOOST_TEST(result.graphic_instance_id == new_id);
            }
            std::vector<std::string> expected{"prepare", "commit", "playAction"};
            if (!success) expected.insert(expected.end(), {"rollback", "discard"});
            BOOST_CHECK_EQUAL_COLLECTIONS(new_operations.begin(), new_operations.end(), expected.begin(), expected.end());
            if (order != "play first") BOOST_CHECK(cleanup_started.wait_for(0s) != std::future_status::ready);
            BOOST_TEST(runtime.list().size() == (success ? 1u : 0u));
            BOOST_TEST(original->lifetime->live_instances == (original == replacement && success ? 1u : 0u));
            BOOST_TEST(replacement->lifetime->live_instances == (success ? 1u : 0u));
            BOOST_TEST(replacement->lifetime->pending_loads == 0u);
            if (success) {
                const auto current = runtime.find_by_cg_layer(7);
                BOOST_REQUIRE(current && current->current_step);
                BOOST_TEST(current->id == new_id);
                BOOST_TEST(*current->current_step == 0);
                BOOST_TEST(runtime.stop(new_id, {}).status_code == 200);
                BOOST_TEST(runtime.dispose(new_id).status_code == 200);
                BOOST_TEST(replacement->lifetime->live_instances == 0u);
            } else {
                BOOST_CHECK(!runtime.find_by_cg_layer(7));
                BOOST_TEST(runtime.load(replacement, "file:///b.mjs", {{"name", "B"}}, {}, 7, false).status_code == 200);
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(runtime_withdraws_an_exact_uuid_while_its_cg_replacement_is_waiting)
{
    std::promise<void> candidate_playing;
    std::promise<void> release_candidate;
    const auto release = release_candidate.get_future().share();
    std::string original;
    std::string candidate;
    std::vector<std::string> original_operations;
    caspar::ograf::graphic_runtime runtime([&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
        const std::string id = request.at("graphicInstanceId").as_string().c_str();
        const std::string operation = request.at("operation").as_string().c_str();
        if (!original.empty() && id != original && operation == "playAction") {
            candidate = id;
            candidate_playing.set_value();
            if (release.wait_for(4s) != std::future_status::ready) throw std::runtime_error("Candidate Play stalled");
            return {{"statusCode", 422}};
        }
        if (id == original) {
            original_operations.push_back(operation);
            if (operation == "dispose") return {{"statusCode", 409}};
        }
        return successful_response(request);
    }, 5s, 5s);

    original = runtime.load(test_manifest(), "file:///a.mjs", {{"name", "A"}}, {}, 7, false).graphic_instance_id;
    auto replacing = std::async(std::launch::async, [&] {
        return runtime.load(test_manifest(), "file:///b.mjs", {{"name", "B"}}, {}, 7, true);
    });
    BOOST_REQUIRE(candidate_playing.get_future().wait_for(3s) == std::future_status::ready);
    runtime.withdraw(original);
    BOOST_TEST(runtime.dispose(original, true).status_code == 409);
    BOOST_REQUIRE(runtime.find(original));
    BOOST_TEST(runtime.find(original)->withdrawn);
    release_candidate.set_value();

    const auto result = replacing.get();
    BOOST_TEST(result.status_code == 422);
    BOOST_TEST(result.graphic_instance_id == candidate);
    BOOST_TEST(!runtime.find(candidate));
    BOOST_CHECK_THROW(runtime.play(original, {}), caspar::ograf::action_error);
    const std::vector<std::string> expected{"withdraw", "dispose"};
    BOOST_CHECK_EQUAL_COLLECTIONS(original_operations.begin(), original_operations.end(), expected.begin(), expected.end());
}

BOOST_AUTO_TEST_CASE(runtime_active_action_holds_resources_past_successful_disposal)
{
    std::promise<void> playing;
    std::promise<void> release_play;
    const auto release = release_play.get_future().share();
    caspar::ograf::graphic_runtime runtime([&](boost::json::object request, std::chrono::milliseconds) {
        if (request.at("operation") == "playAction") {
            playing.set_value();
            if (release.wait_for(4s) != std::future_status::ready) throw std::runtime_error("Play stalled");
        }
        return successful_response(request);
    }, 5s, 5s);

    auto resources = std::make_shared<int>(17);
    const std::weak_ptr<const void> pinned = resources;
    const auto loaded = runtime.load(test_manifest(), "file:///a.mjs", {{"name", "A"}}, {}, std::nullopt, false,
                                     {}, std::move(resources));
    auto play = std::async(std::launch::async, [&] { return runtime.play(loaded.graphic_instance_id, {}); });
    BOOST_REQUIRE(playing.get_future().wait_for(3s) == std::future_status::ready);
    BOOST_TEST(runtime.dispose(loaded.graphic_instance_id).status_code == 200);
    BOOST_TEST(!runtime.find(loaded.graphic_instance_id));
    BOOST_TEST(!pinned.expired());
    release_play.set_value();
    BOOST_TEST(play.get().status_code == 200);
    BOOST_TEST(pinned.expired());
}

BOOST_AUTO_TEST_CASE(runtime_withdraws_first_play_before_the_instance_is_published)
{
    const auto graphic = test_manifest();
    const auto other_revision = test_manifest();
    std::promise<std::string> playing;
    std::promise<void> release_play;
    const auto release = release_play.get_future().share();
    std::string withdrawn;
    caspar::ograf::graphic_runtime runtime([&](boost::json::object request, std::chrono::milliseconds) {
        const auto& operation = request.at("operation");
        if (operation == "playAction") {
            playing.set_value(request.at("graphicInstanceId").as_string().c_str());
            if (release.wait_for(4s) != std::future_status::ready) throw std::runtime_error("First Play stalled");
        } else if (operation == "withdraw") {
            withdrawn = request.at("graphicInstanceId").as_string().c_str();
        }
        return successful_response(request);
    }, 5s, 5s);

    auto active = std::async(std::launch::async, [&] {
        return runtime.load(graphic, "file:///a.mjs", {{"name", "A"}}, {}, 7, true);
    });
    auto id_result = playing.get_future();
    BOOST_REQUIRE(id_result.wait_for(3s) == std::future_status::ready);
    const auto id = id_result.get();
    BOOST_TEST(runtime.list().empty());
    const auto presentation = runtime.presentation_ids(graphic);
    BOOST_REQUIRE_EQUAL(presentation.size(), 1u);
    BOOST_TEST(presentation.front() == id);
    BOOST_TEST(runtime.presentation_ids(other_revision).empty());
    runtime.withdraw(id);
    BOOST_TEST(withdrawn == id);
    release_play.set_value();

    BOOST_CHECK_THROW(active.get(), caspar::ograf::action_error);
    BOOST_TEST(runtime.list().empty());
    BOOST_TEST(runtime.presentation_ids(graphic).empty());
}

BOOST_AUTO_TEST_CASE(runtime_retains_candidate_resources_until_host_discard_is_confirmed)
{
    bool discarding = true;
    std::shared_ptr<const void> host_pin;
    caspar::ograf::graphic_runtime runtime([&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
        const auto operation = request.at("operation");
        if (operation == "prepare") return {{"statusCode", 422}};
        if (operation == "discard") throw caspar::ograf::bridge_timeout("Discard acknowledgement lost");
        if (operation == "status") {
            return {{"statusCode", 200}, {"result", {{"state", discarding ? "discarding" : "absent"}}}};
        }
        return successful_response(request);
    }, 5s, 5s, [&](const auto&, const auto&, const auto& files) { host_pin = files; });

    auto resources = std::make_shared<int>(17);
    const std::weak_ptr<const void> pinned = resources;
    const auto rejected = runtime.load(test_manifest(), "file:///a.mjs", {{"name", "A"}}, {}, std::nullopt, false,
                                       {}, std::move(resources));
    BOOST_TEST(rejected.status_code == 422);
    BOOST_TEST(!pinned.expired());
    BOOST_CHECK_THROW(runtime.play(rejected.graphic_instance_id, {}), caspar::ograf::action_error);
    BOOST_TEST(!pinned.expired());
    discarding = false;
    host_pin.reset();
    BOOST_CHECK_THROW(runtime.play(rejected.graphic_instance_id, {}), caspar::ograf::action_error);
    BOOST_TEST(pinned.expired());
}

BOOST_AUTO_TEST_CASE(runtime_keeps_multiple_cg_layer_owners_on_same_target)
{
    caspar::ograf::graphic_runtime runtime(
        [](boost::json::object request, std::chrono::milliseconds) { return successful_response(request); },
        30s,
        5s);

    const auto first =
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "One"}}, {}, 4, false);
    const auto second =
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Two"}}, {}, 5, false);

    BOOST_TEST(runtime.list().size() == 2u);
    BOOST_REQUIRE(runtime.find_by_cg_layer(4));
    BOOST_REQUIRE(runtime.find_by_cg_layer(5));
    BOOST_TEST(runtime.find_by_cg_layer(4)->id == first.graphic_instance_id);
    BOOST_TEST(runtime.find_by_cg_layer(5)->id == second.graphic_instance_id);

    runtime.dispose(first.graphic_instance_id);

    BOOST_TEST(!runtime.find(first.graphic_instance_id).has_value());
    BOOST_TEST(runtime.find(second.graphic_instance_id).has_value());
    BOOST_TEST(!runtime.find_by_cg_layer(4).has_value());
    BOOST_REQUIRE(runtime.find_by_cg_layer(5));
    BOOST_TEST(runtime.find_by_cg_layer(5)->id == second.graphic_instance_id);
}

BOOST_AUTO_TEST_CASE(runtime_validates_data_and_custom_action_payloads)
{
    caspar::ograf::graphic_runtime runtime(
        [](boost::json::object request, std::chrono::milliseconds) { return successful_response(request); },
        30s,
        5s);

    BOOST_CHECK_THROW(
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", 42}}, {}, {}, false),
        caspar::ograf::action_error);

    const auto loaded =
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Ada"}}, {}, {}, false);
    BOOST_CHECK_NO_THROW(runtime.update(loaded.graphic_instance_id, {{"data", boost::json::object()}}));
    BOOST_CHECK_THROW(
        runtime.invoke_custom(
            loaded.graphic_instance_id, {{"id", "accent"}, {"payload", {{"color", 42}}}}),
        caspar::ograf::action_error);
    BOOST_CHECK_NO_THROW(runtime.invoke_custom(
        loaded.graphic_instance_id, {{"id", "accent"}, {"payload", {{"color", "red"}}}}));
}

BOOST_AUTO_TEST_CASE(runtime_preserves_instance_when_graphic_rejects_dispose)
{
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            if (request.at("operation") == "dispose") {
                return {{"statusCode", 500}, {"statusMessage", "dispose failed"}};
            }
            return successful_response(request);
        },
        30s,
        5s);

    const auto loaded =
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Ada"}}, {}, {}, false);
    const auto result = runtime.dispose(loaded.graphic_instance_id);
    BOOST_TEST(result.status_code == 500);
    BOOST_TEST(result.status_message == "dispose failed");
    BOOST_TEST(runtime.find(loaded.graphic_instance_id).has_value());
}

BOOST_AUTO_TEST_CASE(runtime_preserves_old_instance_when_replacement_fails)
{
    bool fail_next = false;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            if (request.at("operation") == "prepare" && fail_next) {
                return {{"statusCode", 422}, {"statusMessage", "rejected"},
                        {"result", {{"reason", "bad data"}}}, {"currentStep", 3}};
            }
            return successful_response(request);
        },
        30s, 5s);

    const auto old = runtime.load(test_manifest(), "file:///graphic/main.mjs", { {"name", "Old"} }, {}, 5, false);
    fail_next = true;
    const auto rejected = runtime.load(test_manifest(), "file:///graphic/main.mjs", { {"name", "New"} }, {}, 5, false);
    BOOST_TEST(rejected.status_code == 422);
    BOOST_TEST(rejected.result.as_object().at("reason") == "bad data");
    BOOST_TEST(rejected.current_step.value() == 3);
    BOOST_TEST(runtime.find_by_cg_layer(5)->id == old.graphic_instance_id);
    BOOST_TEST(runtime.list().size() == 1);
}

BOOST_AUTO_TEST_CASE(runtime_rejects_replacement_when_stage_changes_during_commit)
{
    std::vector<std::string> operations;
    int stage_revision = 1;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            const std::string operation = request.at("operation").as_string().c_str();
            operations.push_back(operation);
            if (operation == "commit" && operations.size() > 2) {
                ++stage_revision; // A Clear, Swap, or format change wins before stage acceptance.
            }
            return successful_response(request);
        },
        30s, 5s);

    const auto old = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Old"}}, {}, 5, false);
    const int expected_revision = stage_revision;
    BOOST_CHECK_THROW(
        runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "New"}}, {}, 5, false,
                     [&] { return stage_revision == expected_revision; }),
        caspar::ograf::action_error);

    BOOST_REQUIRE(runtime.find_by_cg_layer(5));
    BOOST_TEST(runtime.find_by_cg_layer(5)->id == old.graphic_instance_id);
    BOOST_TEST(runtime.list().size() == 1u);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "rollback") == 1);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "retire") == 0);
}

BOOST_AUTO_TEST_CASE(runtime_keeps_old_instance_when_initial_play_fails)
{
    std::vector<std::string> operations;
    bool fail_play = false;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            const std::string operation = request.at("operation").as_string().c_str();
            operations.push_back(operation);
            if (operation == "playAction" && fail_play) {
                return {{"statusCode", 422}, {"statusMessage", "play rejected"}};
            }
            return successful_response(request);
        },
        30s, 5s);

    const auto old = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Old"}}, {}, 5, false);
    fail_play = true;
    const auto result = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "New"}}, {}, 5, true);
    BOOST_TEST(result.status_code == 422);
    BOOST_TEST(runtime.find_by_cg_layer(5)->id == old.graphic_instance_id);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "commit") == 2);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "rollback") == 1);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "discard") == 1);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "retire") == 0);
}

BOOST_AUTO_TEST_CASE(runtime_reconciles_lost_commit_ack_before_any_new_load)
{
    std::vector<std::string> operations;
    bool lose_ack = false;
    bool status_available = false;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            const std::string operation = request.at("operation").as_string().c_str();
            operations.push_back(operation);
            if (operation == "commit" && lose_ack) {
                lose_ack = false;
                throw caspar::ograf::bridge_timeout("commit acknowledgement lost");
            }
            if (operation == "status") {
                if (!status_available) {
                    throw caspar::ograf::bridge_timeout("status unavailable");
                }
                return {{"statusCode", 200}, {"result", {{"state", "committed"}}}};
            }
            return successful_response(request);
        },
        30s, 5s);

    const auto old = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Old"}}, {}, 5, false);
    lose_ack = true;
    BOOST_CHECK_THROW(runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Lost"}}, {}, 5, false),
                      caspar::ograf::action_error);
    BOOST_TEST(runtime.find_by_cg_layer(5)->id == old.graphic_instance_id);
    const auto prepares_before_retry = std::count(operations.begin(), operations.end(), "prepare");
    BOOST_CHECK_THROW(runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Blocked"}}, {}, 5, false),
                      caspar::ograf::action_error);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "prepare") == prepares_before_retry);

    status_available = true;
    const auto replacement = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Safe"}}, {}, 5,
                                          false);
    BOOST_TEST(runtime.find_by_cg_layer(5)->id == replacement.graphic_instance_id);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "rollback") == 1);
    BOOST_TEST(std::count(operations.begin(), operations.end(), "discard") == 1);
}

BOOST_AUTO_TEST_CASE(runtime_retries_unconfirmed_discard_before_next_load)
{
    bool reject_prepare = true;
    bool discard_available = false;
    int prepare_count = 0;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            const std::string operation = request.at("operation").as_string().c_str();
            if (operation == "prepare") {
                ++prepare_count;
                if (reject_prepare) {
                    return {{"statusCode", 422}, {"statusMessage", "load rejected"}};
                }
            }
            if (operation == "discard" && !discard_available) {
                throw caspar::ograf::bridge_timeout("discard acknowledgement lost");
            }
            if (operation == "status") {
                return {{"statusCode", 200}, {"result", {{"state", "pending"}}}};
            }
            return successful_response(request);
        },
        30s, 5s);

    const auto rejected = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Bad"}}, {}, 5, false);
    BOOST_TEST(rejected.status_code == 422);
    BOOST_CHECK_THROW(runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Blocked"}}, {}, 5,
                                   false), caspar::ograf::action_error);
    BOOST_TEST(prepare_count == 1);

    discard_available = true;
    reject_prepare = false;
    const auto accepted = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Good"}}, {}, 5,
                                       false);
    BOOST_TEST(accepted.status_code == 200);
    BOOST_TEST(prepare_count == 2);
}

BOOST_AUTO_TEST_CASE(runtime_clear_does_not_discard_after_shutdown_begins_during_host_status)
{
    bool failed_load = false;
    bool closing = false;
    unsigned discard_requests = 0;
    unsigned dispose_requests = 0;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            const std::string operation = request.at("operation").as_string().c_str();
            if (failed_load && operation == "prepare") return {{"statusCode", 422}};
            if (operation == "discard") {
                ++discard_requests;
                if (!closing) throw caspar::ograf::bridge_timeout("discard acknowledgement lost");
            }
            if (operation == "status") {
                closing = true;
                return {{"statusCode", 200}, {"result", {{"state", "pending"}}}};
            }
            if (operation == "dispose") ++dispose_requests;
            return successful_response(request);
        }, 30s, 5s);
    const auto healthy = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Healthy"}}, {}, 1, true);
    failed_load = true;
    BOOST_TEST(runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Failed"}}, {}, 2, false).status_code
               == 422);
    BOOST_CHECK_THROW(runtime.dispose(healthy.graphic_instance_id, false, [&] {
        if (closing) throw caspar::ograf::batch_interrupted("shutdown");
    }), caspar::ograf::batch_interrupted);
    BOOST_TEST(discard_requests == 1u);
    BOOST_TEST(dispose_requests == 0u);
    BOOST_TEST(runtime.dispose(healthy.graphic_instance_id).status_code == 200);
}

BOOST_AUTO_TEST_CASE(runtime_stops_a_healthy_layer_while_a_detached_candidate_is_cleaning_up)
{
    bool hold_candidate = false;
    std::string stopped;
    caspar::ograf::graphic_runtime runtime(
        [&](boost::json::object request, std::chrono::milliseconds) -> boost::json::value {
            const std::string operation = request.at("operation").as_string().c_str();
            if (hold_candidate && (operation == "prepare" || operation == "discard")) {
                throw caspar::ograf::bridge_timeout("candidate still running");
            }
            if (operation == "status") {
                return {{"statusCode", 200}, {"result", {{"state", "discarding"}}}};
            }
            if (operation == "stopAction") stopped = request.at("graphicInstanceId").as_string().c_str();
            return successful_response(request);
        },
        30s, 5s);
    const auto healthy = runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Healthy"}}, {}, 1, true);
    hold_candidate = true;
    BOOST_CHECK_THROW(runtime.load(test_manifest(), "file:///graphic/main.mjs", {{"name", "Delayed"}}, {}, 2, false),
                      caspar::ograf::bridge_timeout);
    BOOST_TEST(runtime.stop(healthy.graphic_instance_id, {}).status_code == 200);
    BOOST_TEST(stopped == healthy.graphic_instance_id);
}
