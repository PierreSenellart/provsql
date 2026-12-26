/**
 * @file OperandSharing.h
 * @brief Whether what a comparison compares is used elsewhere in a circuit.
 *
 * A comparison replaced with a Bernoulli @c gate_input of its probability
 * becomes independent of the rest of the circuit.  That is only right if no
 * random quantity it reads is read by anything else.
 */
#ifndef OPERAND_SHARING_H
#define OPERAND_SHARING_H

#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "GenericCircuit.h"

namespace provsql {

/** @brief The references to each gate from the circuit under a root, as it is
 *  when the object is built. */
class OperandSharing {
public:
  OperandSharing(const GenericCircuit &gc, gate_t root) : gc_(gc)
  {
    count({root}, references_, &cmps_);
  }

  /** @brief The comparisons under the root. */
  const std::vector<gate_t> &comparisons() const { return cmps_; }

  /** @brief Whether something random below @p cmp, a comparison under the
   *  root, is also used other than through @p cmp. */
  bool usedElsewhere(gate_t cmp) const
  {
    std::unordered_map<gate_t, unsigned> inside;
    count({cmp}, inside, nullptr);
    for (const auto &[g, n] : inside)
      if (gc_.getGateType(g) != gate_value && references_.at(g) > n)
        return true;
    return false;
  }

private:
  void count(std::vector<gate_t> todo,
             std::unordered_map<gate_t, unsigned> &references,
             std::vector<gate_t> *cmps) const
  {
    std::unordered_set<gate_t> seen;
    while (!todo.empty()) {
      const gate_t g = todo.back(); todo.pop_back();
      if (!seen.insert(g).second) continue;
      if (cmps && gc_.getGateType(g) == gate_cmp) cmps->push_back(g);
      for (gate_t w : gc_.getWires(g)) { ++references[w]; todo.push_back(w); }
    }
  }

  const GenericCircuit &gc_;
  std::unordered_map<gate_t, unsigned> references_;
  std::vector<gate_t> cmps_;
};

}  // namespace provsql

#endif  // OPERAND_SHARING_H
