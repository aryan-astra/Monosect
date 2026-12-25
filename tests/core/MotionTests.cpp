#include "TestSupport.hpp"
#include "ui/Motion.hpp"

#include <limits>

using namespace monosect::ui;

MONOSECT_TEST(motion_settles_and_reverses_from_the_visible_value) {
    Transition hover;
    CHECK(!hover.active(0));
    hover.move(1, 10, 0.18);
    CHECK_NEAR(0, hover.value(10), 1e-6);
    CHECK_NEAR(0.875, hover.value(10.09), 1e-6);
    hover.move(0, 10.09, 0.18);
    CHECK_NEAR(0.875, hover.value(10.09), 1e-6);
    CHECK(hover.value(10.12) < 0.875f);
    hover.move(0, 10.25, 0.18);
    CHECK(!hover.active(10.28));
    CHECK(hover.value(1000) == 0);
    hover.move(1, 1001, 0);
    CHECK(hover.value(1001) == 1);
    CHECK(!hover.active(1001));
}

MONOSECT_TEST(progress_never_leads_the_job_and_resets_for_retries) {
    ProgressFill progress;
    CHECK(progress.sample(0.5f, 1, true) == 0);
    CHECK(progress.active(1));
    const float half = progress.sample(0.5f, 1.11, true);
    CHECK(half > 0 && half < 0.5f);
    CHECK(progress.sample(0.2f, 1.12, true) == 0.2f);
    CHECK(!progress.active(1.12));
    CHECK(progress.sample(0.8f, 2, false) == 0.8f);
    CHECK(progress.sample(1, 3, true) == 1);
    progress.reset();
    CHECK(progress.sample(0.5f, 4, true) == 0);
    CHECK(progress.sample(0.5f, 100, true) == 0.5f);
    CHECK(!progress.active(100));
    CHECK(progress.sample(std::numeric_limits<float>::quiet_NaN(), 101, true) == 0);
}
