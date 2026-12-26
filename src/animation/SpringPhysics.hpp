#pragma once

#include <hyprutils/animation/AnimationManager.hpp>

namespace Animation::SpringPhysics {

    struct SSpringParams {
        double               stiffness = 250.0;
        double               damping   = 25.0;
        double               mass      = 1.0;

        static SSpringParams fromDampingRatio(double stiffness, double dampingRatio, double mass = 1.0);
        static SSpringParams fromHyprutilsSpring(const Hyprutils::Animation::SSpringCurve& curve);
    };

    struct SSpringSample {
        double displacement = 0.0;
        double velocity     = 0.0;
    };

    // Analytically solves m * x'' + c * x' + k * x = 0 for displacement x(t) and velocity x'(t)
    // across underdamped, critically damped, and overdamped regimes.
    SSpringSample solveSpringPhysics(double initialDisplacement, double initialVelocity, double elapsedSec, const SSpringParams& params);

    // Upper bound on future |displacement| derived from remaining mechanical energy.
    double springDisplacementBound(double displacement, double velocity, const SSpringParams& params);

    // Returns true once remaining spring energy cannot leave a +/- epsilon neighborhood of target.
    bool isSpringTailSettled(double displacement, double velocity, const SSpringParams& params, double epsilon);

}
