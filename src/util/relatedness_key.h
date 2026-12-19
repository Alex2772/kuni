#pragma once

#include <cmath>

namespace util {

/**
 * @brief The relatedness quantised to three decimals - one key for the listing order of the query results and
 *        for the diaryMinRelatedness bar.
 * @details
 * The embedding endpoint is not bit-reproducible: a freshly embedded vector and the vector it is stored as
 * differ in the last bits, which moves a note's relatedness at about 1e-7. The listing prints two decimals, so
 * the key quantises to one more decimal than that and nothing the model can see is collapsed; the raw value
 * stays in use where a threshold compares against a configured quantity (the bar key is the key of
 * diaryMinRelatedness).
 */
inline long relatednessKey(double relatedness) { return std::lround(relatedness * 1000.0); }

}   // namespace util
