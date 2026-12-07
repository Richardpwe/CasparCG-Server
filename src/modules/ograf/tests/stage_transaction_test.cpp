#include <boost/test/unit_test.hpp>

#include <common/diagnostics/graph.h>
#include <common/memory.h>

#include <core/producer/frame_producer.h>
#include <core/producer/stage.h>
#include <core/video_format.h>
#include <modules/ograf/service/stage_load.h>

#include <memory>
#include <stdexcept>

namespace {

class rejecting_producer final : public caspar::core::const_producer
{
  public:
    rejecting_producer()
        : const_producer(caspar::core::draw_frame{}, caspar::core::draw_frame{})
    {
    }

    void leading_producer(const caspar::spl::shared_ptr<caspar::core::frame_producer>&) override
    {
        throw std::runtime_error("producer refused stage activation");
    }
};

caspar::spl::shared_ptr<caspar::core::frame_producer> test_producer()
{
    return caspar::spl::make_shared<caspar::core::const_producer>(caspar::core::draw_frame{},
                                                                  caspar::core::draw_frame{});
}

caspar::core::video_format_desc test_format()
{
    return caspar::core::video_format_repository().find_format(caspar::core::video_format::pal);
}

} // namespace

BOOST_AUTO_TEST_CASE(ograf_load_requires_a_free_layer_or_existing_ograf_foreground)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    const auto empty        = stage.snapshot_layer(20).get();
    BOOST_CHECK(caspar::ograf::stage_load_conflict(empty) == nullptr);
    const auto source = test_producer();
    stage.load(20, source, false, false).get();
    BOOST_CHECK(caspar::ograf::stage_load_conflict(stage.snapshot_layer(20).get()) != nullptr);
    BOOST_TEST(!stage.conditional_install(20, test_producer(), empty).get());
    BOOST_TEST(stage.background(20).get() == source);
    stage.play(20).get();
    BOOST_CHECK(caspar::ograf::stage_load_conflict(stage.snapshot_layer(20).get()) != nullptr);
    BOOST_TEST(stage.foreground(20).get() == source);
}

BOOST_AUTO_TEST_CASE(stage_rejects_stale_ograf_install_after_clear)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    auto old = test_producer();
    stage.load(20, old, false, true).get();
    const auto expected = stage.snapshot_layer(20).get();
    stage.clear(20).get();

    BOOST_TEST(!stage.conditional_install(20, test_producer(), expected).get());
    BOOST_TEST(stage.foreground(20).get() == caspar::core::frame_producer::empty());
}

BOOST_AUTO_TEST_CASE(stage_clear_invalidates_an_in_flight_snapshot_of_an_empty_layer)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    const auto snapshot = stage.snapshot_layer(20).get();
    stage.clear(20).get();

    BOOST_TEST(!stage.conditional_install(20, test_producer(), snapshot).get());
}

BOOST_AUTO_TEST_CASE(stage_clears_on_other_empty_layers_preserve_the_snapshot)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    const auto snapshot = stage.snapshot_layer(20).get();
    for (int layer = 100; layer < 1100; ++layer) stage.clear(layer).get();

    BOOST_TEST(stage.conditional_install(20, test_producer(), snapshot).get());
}

BOOST_AUTO_TEST_CASE(stage_only_shares_layer_revisions_with_current_snapshots)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    std::weak_ptr<const caspar::core::stage_layer_revision> revision;
    {
        const auto first  = stage.snapshot_layer(20).get();
        const auto second = stage.snapshot_layer(20).get();
        BOOST_CHECK(first.layer_revision == second.layer_revision);
        BOOST_CHECK(first.layer_revision != stage.snapshot_layer(21).get().layer_revision);
        revision = first.layer_revision;
    }

    BOOST_TEST(revision.expired());
}

BOOST_AUTO_TEST_CASE(stage_accepts_ograf_install_only_with_matching_snapshot)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    auto old = test_producer();
    auto candidate = test_producer();
    stage.load(20, old, false, true).get();
    const auto expected = stage.snapshot_layer(20).get();

    BOOST_TEST(stage.conditional_install(20, candidate, expected).get());
    BOOST_TEST(stage.foreground(20).get() == candidate);
    BOOST_TEST(!stage.conditional_install(20, old, expected).get());
    BOOST_TEST(stage.foreground(20).get() == candidate);
}

BOOST_AUTO_TEST_CASE(stage_keeps_foreground_and_background_when_ograf_activation_throws)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    auto old = test_producer();
    auto background = test_producer();
    stage.load(20, old, false, true).get();
    stage.load(20, background, false, false).get();
    const auto expected = stage.snapshot_layer(20).get();

    BOOST_CHECK_THROW(stage.conditional_install(20, caspar::spl::make_shared<rejecting_producer>(), expected).get(),
                      std::runtime_error);
    const auto actual = stage.snapshot_layer(20).get();
    BOOST_TEST(actual.foreground == expected.foreground);
    BOOST_TEST(actual.background == expected.background);
    BOOST_CHECK(actual.layer_revision == expected.layer_revision);
}

BOOST_AUTO_TEST_CASE(stage_rejects_stale_ograf_install_after_background_and_swap)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    auto old = test_producer();
    auto background = test_producer();
    stage.load(20, old, false, true).get();
    const auto before_background = stage.snapshot_layer(20).get();
    stage.load(20, background, false, false).get();
    BOOST_TEST(!stage.conditional_install(20, test_producer(), before_background).get());
    BOOST_TEST(stage.foreground(20).get() == old);
    BOOST_TEST(stage.background(20).get() == background);

    stage.load(21, test_producer(), false, true).get();
    const auto before_swap = stage.snapshot_layer(20).get();
    stage.swap_layer(20, 21, false).get();
    BOOST_TEST(!stage.conditional_install(20, test_producer(), before_swap).get());
}

BOOST_AUTO_TEST_CASE(stage_rejects_stale_ograf_install_after_format_change)
{
    caspar::core::stage stage(1, caspar::spl::make_shared<caspar::diagnostics::graph>(), test_format());
    stage.load(20, test_producer(), false, true).get();
    const auto expected = stage.snapshot_layer(20).get();
    stage.video_format_desc(test_format()).get();
    BOOST_TEST(!stage.conditional_install(20, test_producer(), expected).get());
    BOOST_TEST(stage.foreground(20).get() == caspar::core::frame_producer::empty());
}
