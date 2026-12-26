import Foundation

/// GameController reports the scroll axes separately. The guest mouse accepts whole wheel notches.
/// A mouse wheel turns in whole units (one per detent), and a unit is a notch at the default
/// speed; a trackpad streams fractions of a notch, four units to a notch at the default speed.
/// Notches are paced to 24 a second per axis so a burst does not flood the guest.
struct ScrollWheel {
    private struct Axis {
        var remainder = 0.0
        var nextStep = 0.0

        mutating func step(_ delta: Double, at now: TimeInterval) -> Int32 {
            guard delta.isFinite, delta != 0 else { return 0 }
            if delta.sign != remainder.sign {
                remainder = 0
            }
            remainder += delta
            guard abs(remainder) >= 1 else { return 0 }
            guard now >= nextStep else {
                remainder = remainder.sign == .minus ? -1 : 1
                return 0
            }
            let step: Int32 = remainder < 0 ? -1 : 1
            remainder = remainder.truncatingRemainder(dividingBy: 1)
            nextStep = now + 1.0 / 24
            return step
        }
    }

    private var horizontal = Axis(), vertical = Axis()

    mutating func move(dx: Float, dy: Float, scale: Float, at now: TimeInterval) -> (x: Int32, y: Int32) {
        func gained(_ value: Float) -> Double {
            let raw = Double(value)
            // A whole unit is a wheel detent; a fraction is trackpad motion.
            let gain = abs(raw) >= 0.5 ? 1.0 : 0.25
            return raw * gain * Double(scale)
        }
        return (horizontal.step(gained(dx), at: now), vertical.step(-gained(dy), at: now))
    }
}
