#pragma once

#include <string>

namespace itk {

// Built-in pure C++17 CERN ROOT TFile/TBasket reader (zero external ROOT dependency).
// Reads CalibrationTree branches (`pixID`, `charges`, `tots`), decompresses ZLIB/raw
// TBasket records via vendored MIT miniz, and writes a bit-exact .itkbin v1 cache.
bool extract_root_builtin(const std::string& root_path,
                          const std::string& out_bin_path,
                          std::string& err_msg);

} // namespace itk
