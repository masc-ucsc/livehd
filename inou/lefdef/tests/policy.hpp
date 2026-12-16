// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "inou/lefdef/tech_profile.hpp"

// Independent test policies. The same input strings exercise the LEF reader,
// routing policy, nonuniform tracks, via stacks and macro-grid planning.
namespace livehd::physical::fixture {
inline constexpr const char* staggered = R"(NAME staggered; IO M4 M5; ROUTE M1 M2 V1 M3 V2 M2 M3 M4 M5 M6 M7;
TRACK Pad .116 .080 .116 .080; TRACK M9 .116 .080 .116 .080; TRACK M8 .116 .080 .116 .080;
TRACK M7 .016 .064 .016 .064; TRACK M6 .012 .048 .016 .064; TRACK M5 .012 .048 .012 .048;
TRACK M4 .009 .036 .012 .048; TRACK M3 .009 .036 .009 .036;
TRACK M2 .009 .036 .045 .270; TRACK M2 .009 .036 .081 .270; TRACK M2 .009 .036 .117 .270;
TRACK M2 .009 .036 .153 .270; TRACK M2 .009 .036 .189 .270; TRACK M2 .009 .036 .225 .270;
TRACK M2 .009 .036 .270 .270; TRACK M1 .009 .036 .009 .036;
TAP row_anchor 25 2; HOLD_BUFFER delay_pair; CAPACITY .14 .25 .25;
GRID pg_staggered M6 VDD VSS M1 M2; REFERENCE staggered 1; POWER VDD VDDPE VDDCE; GROUND VSS VSSE;
STRIPE M5 .120 .072 5.4 .300; STRIPE M6 .288 .096 5.4 .513; CONNECT M1 M2; CONNECT M2 M5; CONNECT M5 M6;
MACRO 2 N S FS FN; MACRO_CONNECT M4 M5; MACRO 2 W E FE FW; MACRO_CONNECT M4 M5;)";
inline constexpr const char* vertical = R"(NAME vertical; IO metal5 metal6;
ROUTE metal1 metal2 via1 metal3 via2 metal2 metal3 metal4 metal5 metal6 metal7 metal8 metal9;
TAP small_anchor 120 2; HOLD_BUFFER short_delay; CAPACITY 0 0 .25;
GRID pg_vertical metal7 VDD VSS metal1; REFERENCE vertical 1; POWER VDD VDDPE VDDCE; GROUND VSS VSSE;
STRIPE metal4 .48 27.52 56 2; STRIPE metal7 1.4 13.6 30 2; CONNECT metal1 metal4; CONNECT metal4 metal7;
MACRO 2 N S FS FN; MACRO_STRIPE metal5 .93 4.07 10 2; MACRO_STRIPE metal6 .93 4.07 10 2;
MACRO_CONNECT metal4 metal5; MACRO_CONNECT metal5 metal6; MACRO_CONNECT metal6 metal7;
MACRO 2 W E FE FW; MACRO_STRIPE metal6 .93 19.07 40 2; MACRO_CONNECT metal4 metal6; MACRO_CONNECT metal6 metal7;)";
inline constexpr const char* wide = R"(NAME wide; IO met3 met2; ROUTE li1 met1 mcon met2 via met1 met2 met3 met4 met5;
TAP wide_anchor 14 0; HOLD_BUFFER wide_delay; CAPACITY .10 .20 .2; PARTIAL_TRACKS;
GRID pg_wide met5 VDD VSS met1; REFERENCE wide 1; POWER VDD VDDPE VDDCE VPWR VPB; GROUND VSS VSSE VGND VNB;
STRIPE met4 1.60 11.97 27.14 13.57; STRIPE met5 1.60 12 27.2 13.6; CONNECT met1 met4; CONNECT met4 met5;
MACRO 2 ALL OVER_BOUNDARY; MACRO_CONNECT met4 met5;)";
inline constexpr const char* front = "NAME front; IO M2 M3; ROUTE M1 M2 V1 M3 V2 M2 M3 M4 M5 M6 M7 M8 M9;";
inline const auto& policies() {
  static const std::array policies{parse_tech_policy(staggered), parse_tech_policy(vertical), parse_tech_policy(wide), parse_tech_policy(front)};
  return policies;
}
inline const Tech_profile& profile(std::string_view name) {
  for (const auto& p : policies()) {
    if (p->name == name || (!p->pg.name.empty() && p->pg.name == name)) {
      return *p;
    }
  }
  throw std::invalid_argument("unknown test policy");
}
inline std::string properties(std::string value) {
  std::replace(value.begin(), value.end(), '\n', ' ');
  return "PROPERTYDEFINITIONS\n LIBRARY LHD_POLICY STRING \"" + value + "\" ;\nEND PROPERTYDEFINITIONS\n";
}
}  // namespace livehd::physical::fixture
