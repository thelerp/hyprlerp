#include "SpringPhysics.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Animation::SpringPhysics {

    namespace {
        constexpr double MIN_MASS_STIFFNESS = 1e-4;
        constexpr double CRITICAL_ZETA_EPS  = 1e-4;

        void             sanitizeParams(const SSpringParams& params, double& outMass, double& outStiffness, double& outDamping) {
            outMass      = std::max(MIN_MASS_STIFFNESS, std::isfinite(params.mass) ? params.mass : 1.0);
            outStiffness = std::max(MIN_MASS_STIFFNESS, std::isfinite(params.stiffness) ? params.stiffness : 250.0);
            outDamping   = std::max(0.0, std::isfinite(params.damping) ? params.damping : 25.0);
        }
    }

    SSpringParams SSpringParams::fromDampingRatio(double stiffness, double dampingRatio, double mass) {
        const double m    = std::max(MIN_MASS_STIFFNESS, std::isfinite(mass) ? mass : 1.0);
        const double k    = std::max(MIN_MASS_STIFFNESS, std::isfinite(stiffness) ? stiffness : 250.0);
        const double zeta = std::max(0.0, std::isfinite(dampingRatio) ? dampingRatio : 1.0);
        return SSpringParams{
            .stiffness = k,
            .damping   = 2.0 * zeta * std::sqrt(k * m),
            .mass      = m,
        };
    }

    SSpringParams SSpringParams::fromHyprutilsSpring(const Hyprutils::Animation::SSpringCurve& curve) {
        return SSpringParams{
            .stiffness = static_cast<double>(curve.stiffness),
            .damping   = static_cast<double>(curve.damping),
            .mass      = static_cast<double>(curve.mass),
        };
    }

    SSpringSample solveSpringPhysics(double initialDisplacement, double initialVelocity, double elapsedSec, const SSpringParams& params) {
        if (!std::isfinite(initialDisplacement) || !std::isfinite(initialVelocity) || !std::isfinite(elapsedSec))
            return {.displacement = 0.0, .velocity = 0.0};

        if (elapsedSec <= 0.0)
            return {.displacement = initialDisplacement, .velocity = initialVelocity};

        double m = 1.0;
        double k = 250.0;
        double c = 25.0;
        sanitizeParams(params, m, k, c);

        const double w0   = std::sqrt(k / m);
        const double zeta = c / (2.0 * std::sqrt(k * m));
        const double beta = zeta * w0;
        const double x0   = initialDisplacement;
        const double v0   = initialVelocity;
        const double t    = elapsedSec;

        double       disp = 0.0;
        double       vel  = 0.0;

        if (std::abs(zeta - 1.0) < CRITICAL_ZETA_EPS) {
            const double env = std::exp(-w0 * t);
            const double a   = v0 + w0 * x0;
            disp             = env * (x0 + a * t);
            vel              = env * (v0 - a * w0 * t);
        } else if (zeta < 1.0) {
            const double env    = std::exp(-beta * t);
            const double wd     = w0 * std::sqrt(1.0 - zeta * zeta);
            const double sinVal = std::sin(wd * t);
            const double cosVal = std::cos(wd * t);
            const double c2     = (v0 + beta * x0) / wd;
            disp                = env * (x0 * cosVal + c2 * sinVal);
            vel                 = env * (v0 * cosVal - (x0 * wd + beta * c2) * sinVal);
        } else {
            // Evaluate using the two strictly negative real roots so large t cannot overflow cosh/sinh.
            const double wd = w0 * std::sqrt(zeta * zeta - 1.0);
            const double r1 = -beta + wd;
            const double r2 = -beta - wd;
            const double a  = (v0 - r2 * x0) / (2.0 * wd);
            const double b  = x0 - a;
            const double e1 = std::exp(r1 * t);
            const double e2 = std::exp(r2 * t);
            disp            = a * e1 + b * e2;
            vel             = a * r1 * e1 + b * r2 * e2;
        }

        if (!std::isfinite(disp) || !std::isfinite(vel))
            return {.displacement = 0.0, .velocity = 0.0};

        return {.displacement = disp, .velocity = vel};
    }

    double springDisplacementBound(double displacement, double velocity, const SSpringParams& params) {
        if (!std::isfinite(displacement) || !std::isfinite(velocity))
            return std::numeric_limits<double>::infinity();

        double m = 1.0;
        double k = 250.0;
        double c = 25.0;
        sanitizeParams(params, m, k, c);

        return std::hypot(displacement, velocity * std::sqrt(m / k));
    }

    bool isSpringTailSettled(double displacement, double velocity, const SSpringParams& params, double epsilon) {
        if (!std::isfinite(displacement) || !std::isfinite(velocity))
            return true;

        if (!std::isfinite(epsilon) || epsilon <= 0.0)
            return false;

        const double bound = springDisplacementBound(displacement, velocity, params);
        return std::isfinite(bound) && bound < epsilon;
    }

}
