// =============================================================================
//  B2DlNu_functions.h
//
//  Candidate builder for   B0  -> D-  l+ nu (X),  D-  -> K+ pi- pi-
//                          Bs0 -> Ds- l+ nu (X),  Ds- -> K+ K-  pi-     (+
//                          c.c.)
//  in FCC-ee Delphes (IDEA) EDM4hep samples.  l = mu or e.
//
//  * No MC information is used anywhere in the candidate building:
//      - no MC-seeded vertices,
//      - no truth hadron PID (ReconstructedParticles.type / "Rec_type" is never
//        read).  K/pi mass assignments follow from the charges alone, see
//        below.
//      - leptons are taken from the Delphes reconstructed Muon / Electron
//        collections.
//  * MC truth is only read by truthMatch(), which labels candidates after the
//    fact and can simply be dropped.
//
//  Vertexing uses F. Bedeschi's VertexFit / VertexMore (shipped with Delphes
//  and already used by FCCAnalyses' VertexFitterSimple):
//      1. PV:   all tracks + beam-spot constraint, iteratively dropping the
//               worst track (same algorithm as
//               VertexFitterSimple::get_PrimaryTracks).
//      2. D:    3-track vertex fit; VertexMore then provides the track momenta
//               at the vertex and the D "pseudo-track" (helix + covariance).
//      3. B:    2-"track" vertex fit of the D pseudo-track with the lepton.
//
//  Mass hypotheses without PID.  For a 3-track combination with total charge
//  +-1, call "o" the track whose charge is opposite to the total and s1, s2 the
//  two same-sign tracks.  Then
//      D+  -> K- pi+ pi+ :  K = o,           pi = s1, s2      (1 assignment)
//      Ds+ -> K+ K-  pi+ :  K = o and s1/s2, pi = s2/s1       (2 assignments)
//  All three masses are stored for every candidate (useful for reflection
//  vetoes), and one candidate is written per assignment that falls inside its
//  mass window.
//
//  All lengths in mm, momenta/masses in GeV.
// =============================================================================
#ifndef B2DLNU_FUNCTIONS_H
#define B2DLNU_FUNCTIONS_H

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iostream>
#include <map>
#include <mutex>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

#include "ROOT/RVec.hxx"
#include "TMatrixDSym.h"
#include "TVector3.h"
#include "TVectorD.h"

#include "edm4hep/MCParticleData.h"
#include "edm4hep/ReconstructedParticleData.h"
#include "edm4hep/TrackState.h"

#include "FCCAnalyses/VertexingUtils.h"
#include "TrackCovariance/VertexFit.h"  // from Delphes
#include "TrackCovariance/VertexMore.h" // from Delphes

namespace B2DlNu {

// ----------------------------------------------------------------- constants
constexpr double kMpi = 0.13957039;
constexpr double kMK = 0.493677;
constexpr double kMmu = 0.1056584;
constexpr double kMe = 0.000510999;
constexpr double kMDp = 1.86966;
constexpr double kMDs = 1.96835;

// ----------------------------------------------------------------
// configuration Change from python with e.g.  ROOT.B2DlNu.cfg().lep_pMin = 3.0
struct Config {
  // magnetic field (T).  IDEA = 2 T (also hard-coded in FCCAnalyses).
  double Bz = 2.0;

  // beam spot, in mm.  Defaults: winter2023 Z-pole samples.
  double bs_x = 0., bs_y = 0., bs_z = 0.;
  double bs_sx = 5.96e-3, bs_sy = 23.8e-6, bs_sz = 0.397;
  double pv_chi2Max = 25.; // max chi2 contribution of a track to the PV
  // Only tracks with |d0|/sigma(d0) below this value (d0 w.r.t. the beam line,
  // beam-spot size included in sigma) enter the PV fit.  The FCC-ee beam spot
  // is so small transversely that this removes most b/c decay products before
  // any fit, which makes the PV several times faster.  <= 0 : use all tracks.
  double pv_d0SigMax = 3.;

  // lepton
  double lep_pMin = 2.0;

  // D daughters
  double had_pMin = 0.5;       // momentum of each hadron track
  double had_cosMin = 0.5;     // cos(angle) between each hadron and the lepton
  bool had_vetoLeptons = true; // reco e/mu are not used as D daughters

  // D candidate
  double D_pMin = 5.0; // momentum of the 3-track system
  double D_mWinPre =
      0.060; // +- window on the pre-fit mass (cheap, before any fit)
  double D_mWin =
      0.030; // +- window on the mass at the fitted vertex (resolution 1-2 MeV,
             //    so this keeps generous sidebands)
  double D_chi2Max = 15.; // vertex chi2 (3 dof)

  // B candidate
  double B_chi2Max = 10.; // D + lepton vertex chi2 (1 dof)
  double B_mMin = 3.0;    // visible mass m(D l)
  double B_mMax = 5.5;
  double B_fdSigMin = 3.0; // PV -> B vertex flight-distance significance
  double B_cosPointMin =
      0.98; // cos(angle) between visible momentum and PV -> B direction
  double D_fdSigMin =
      0.0; // (B -> D vertex distance along p(D)) / error : D downstream of B
  bool keepWrongSign = true; // also keep D+ l+ (flagged; combinatorial control)
};
inline Config &cfg() {
  static Config c;
  return c;
}

// --------------------------------------------------------- fitter log filter
// Delphes' VertexFit prints "...RegInv: null determinant for N = 2" on
// std::cout whenever one of its internal matrix inversions is singular.  It
// happens in a small fraction of the PV fits, the fit still returns a sensible
// vertex, and there is no switch to turn the message off.  silenceFitter()
// installs (once) a filter on std::cout that drops exactly those lines and
// passes everything else through unchanged.  Thread-safe.
class CoutFilter : public std::streambuf {
public:
  explicit CoutFilter(std::streambuf *dest) : m_dest(dest) {}

protected:
  int_type overflow(int_type ch) override {
    if (traits_type::eq_int_type(ch, traits_type::eof()))
      return traits_type::not_eof(ch);
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string &line =
        m_lines[std::this_thread::get_id()]; // one pending line per thread
    line.push_back(traits_type::to_char_type(ch));
    if (line.back() == '\n') {
      if (!unwanted(line))
        m_dest->sputn(line.data(), static_cast<std::streamsize>(line.size()));
      line.clear();
    }
    return ch;
  }
  int sync() override {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string &line = m_lines[std::this_thread::get_id()];
    if (!line.empty() && !unwanted(line)) {
      // partial line (e.g. a progress bar): pass it on
      m_dest->sputn(line.data(), static_cast<std::streamsize>(line.size()));
      line.clear();
    }
    return m_dest->pubsync();
  }

private:
  static bool unwanted(const std::string &line) {
    return line.find("RegInv: null determinant") != std::string::npos;
  }
  std::streambuf *m_dest;
  std::mutex m_mutex;
  std::map<std::thread::id, std::string> m_lines;
};
inline void silenceFitter() {
  // function-local static: installed exactly once
  static CoutFilter *filter = [] {
    CoutFilter *f = new CoutFilter(std::cout.rdbuf());
    std::cout.rdbuf(f);
    return f;
  }();
  (void)filter;
}

// ------------------------------------------------------------------- outputs
struct PrimaryVertex {
  bool ok = false;
  double x = 0., y = 0., z = 0.;
  double cov[6] = {0., 0., 0., 0., 0., 0.}; // xx, xy, yy, xz, yz, zz
  double chi2 = -1.; // total chi2 (ndf = 2*ntracks, beam spot included)
  int ntracks = 0;
  std::vector<int> tracks; // indices (in the track collection) used in the PV
};

struct Cand {
  // --- what it is
  int D_hyp = 0;     // 411 (D+ -> K pi pi) or 431 (Ds+ -> K K pi)
  int D_q = 0;       // charge of the D candidate
  int lep_q = 0;     // charge of the lepton
  int lep_type = 0;  // 13 or 11  (Delphes reco muon / electron)
  int rightSign = 0; // 1 if D and lepton have opposite charge
  // --- indices in ReconstructedParticles
  //     h0: the opposite-sign track, always a kaon
  //     h1: pion (D+) or the second kaon (Ds+)
  //     h2: pion
  int h0_idx = -1, h1_idx = -1, h2_idx = -1, lep_idx = -1;
  // --- D vertex
  float D_m = 0.; // mass under D_hyp, momenta at the D vertex
  float D_mKpipi = 0., D_mKKpi = 0., D_mKKpi_swap = 0.; // all assignments
  float D_mKK = 0.;  // m(h0 h1) as KK  (phi for Ds)
  float D_mKpi = 0.; // m(h0 h2) as K pi (K*0)
  float D_chi2 = 0.; // 3 dof
  float D_x = 0., D_y = 0., D_z = 0.;
  float D_px = 0., D_py = 0., D_pz = 0., D_p = 0.;
  float D_fd = 0.,
        D_fdErr = 0.; // B->D vertex distance along p(D), and its error
  float D_fdPV = 0.;  // PV->D vertex distance
  // --- daughters (momenta at the D vertex)
  float h0_p = 0., h1_p = 0., h2_p = 0.;
  float h0_ipChi2 = 0., h1_ipChi2 = 0.,
        h2_ipChi2 = 0.; // 2D impact-parameter chi2 w.r.t. PV
  // --- lepton (momentum at the B vertex)
  float lep_px = 0., lep_py = 0., lep_pz = 0., lep_p = 0.;
  float lep_ipChi2 = 0.;
  // --- B vertex
  float B_chi2 = 0.; // 1 dof
  float B_x = 0., B_y = 0., B_z = 0.;
  float B_m = 0.;     // visible mass m(D l), D mass fixed to PDG
  float B_mCorr = 0.; // sqrt(m^2 + pT^2) + pT, pT w.r.t. flight direction
  float B_px = 0., B_py = 0., B_pz = 0., B_p = 0.; // visible momentum
  float B_fd = 0., B_fdErr = 0.; // PV->B flight distance and its error
  float B_cosPoint = 0.;         // cos(visible momentum, flight direction)
};

struct Truth {
  // true PDG of the four tracks (0 if unmatched)
  int h0_pdg = 0, h1_pdg = 0, h2_pdg = 0, lep_pdg = 0;
  // PDG of the charm hadron all three hadrons come from (0 if they do not
  // share one).  Intermediate strong resonances (phi, K*, rho...) are allowed.
  int D_pdg = 0;
  int D_idx = -1; // its index in the Particle collection
  int D_nDau =
      0; // number of stable daughters of that hadron (3 = no extra pi0 etc.)
  int D_hypOK = 0;     // 1 if track identities agree with the mass assignment
  int D_motherPdg = 0; // direct mother of the D (B0, D*+, D1...)
  int B_pdg = 0;       // first b-hadron ancestor of the D (0 if prompt charm)
  int B_idx = -1;
  int lep_motherPdg = 0;   // direct mother of the lepton
  int lep_fromSameB = 0;   // lepton descends from the same b hadron as the D
  int lep_directFromB = 0; // ... and is a direct daughter of it
  // 0: D candidate is not a true D+/Ds (or wrong mass assignment)
  // 1: true D,   lepton unrelated to the D's b hadron (or D not from a b)
  // 2: true D,   lepton from the same b hadron but not a direct daughter (tau,
  // b->c->l, ...) 3: true D,   lepton is a direct daughter of the same b hadron
  //              (semileptonic b -> D l nu X; use D_motherPdg / B_pdg to
  //               separate the exclusive mode from D*, D** feed-down, B+ ...)
  int cat = 0;
};

// generic accessor:  B2DlNu::get(cands, &B2DlNu::Cand::D_m)
template <typename S, typename T>
ROOT::VecOps::RVec<T> get(const ROOT::VecOps::RVec<S> &v, T S::*member) {
  ROOT::VecOps::RVec<T> out;
  out.reserve(v.size());
  for (const auto &c : v)
    out.push_back(c.*member);
  return out;
}

// ------------------------------------------------------- per-track PID inputs
//  dN/dx and time of flight are properties of the *tracks*.  The functions
//  below return them for every track of the event (same order as the track
//  collection, EFlowTrack), and legValue() then picks out the track of one leg
//  (h0, h1, h2 or lep) of every candidate.  Nothing here is used in the
//  selection.  The functions are templated on the EDM4hep types so that they
//  do not depend on the EDM4hep version (TrackerHitData / TrackerHit3DData).

// dN/dx [clusters / mm] from a collection with one edm4hep::Quantity per track
// (winter2023: EFlowTrack_2, stored per metre).  -1 where there is none.
template <typename Q>
ROOT::VecOps::RVec<float> trackDNdx(const ROOT::VecOps::RVec<Q> &quantities,
                                    std::size_t nTracks) {
  ROOT::VecOps::RVec<float> out(nTracks, -1.f);
  if (quantities.size() != nTracks)
    return out; // not one per track: cannot be matched by position
  for (std::size_t i = 0; i < nTracks; ++i)
    out[i] = quantities[i].value / 1000.f;
  return out;
}

// Time of flight [ps] = time of the last hit of the track (at the calorimeter
// face) - time of its first hit (the track origin).  -1 where not available.
// Hit indices as in FCCAnalyses' ReconstructedTrack::tracks_TOF.
template <typename T, typename H>
ROOT::VecOps::RVec<float> trackFlightTime(const ROOT::VecOps::RVec<T> &tracks,
                                          const ROOT::VecOps::RVec<H> &hits) {
  ROOT::VecOps::RVec<float> out;
  out.reserve(tracks.size());
  for (const auto &t : tracks) {
    const bool ok = t.trackerHits_end > t.trackerHits_begin &&
                    t.trackerHits_end <= hits.size();
    out.push_back(
        ok ? static_cast<float>(
                 1e12 * (static_cast<double>(hits[t.trackerHits_end - 1].time) -
                         static_cast<double>(hits[t.trackerHits_begin].time)))
           : -1.f);
  }
  return out;
}

// Polar angle [rad] of every track, from its track state
inline ROOT::VecOps::RVec<float>
trackTheta(const ROOT::VecOps::RVec<edm4hep::TrackState> &states) {
  ROOT::VecOps::RVec<float> out;
  out.reserve(states.size());
  for (const auto &s : states)
    out.push_back(std::atan2(1.f, s.tanLambda));
  return out;
}

// Value of a per-track quantity for one leg of every candidate, e.g.
//   B2DlNu::legValue(Cands, &B2DlNu::Cand::h0_idx, ReconstructedParticles,
//   Trk_dNdx)
// -1 if the leg has no track or the quantity is missing.
inline ROOT::VecOps::RVec<float>
legValue(const ROOT::VecOps::RVec<Cand> &cands, int Cand::*leg,
         const ROOT::VecOps::RVec<edm4hep::ReconstructedParticleData> &rps,
         const ROOT::VecOps::RVec<float> &perTrack) {
  ROOT::VecOps::RVec<float> out;
  out.reserve(cands.size());
  for (const auto &c : cands) {
    const int rp = c.*leg;
    float value = -1.f;
    if (rp >= 0 && rp < static_cast<int>(rps.size()) &&
        rps[rp].tracks_begin < perTrack.size())
      value = perTrack[rps[rp].tracks_begin];
    out.push_back(value);
  }
  return out;
}

// ------------------------------------------------------------------ internals
namespace detail {

struct Trk {
  int rp = -1; // index in ReconstructedParticles
  int tk = -1; // index in the track-state collection
  int q = 0;
  int lep = 0;  // 0, 11, 13
  TVector3 p;   // momentum at the point of closest approach to the z axis
  TVectorD par; // Delphes convention, mm
  TMatrixDSym cov;
};

inline double mass(const TVector3 &p1, double m1, const TVector3 &p2,
                   double m2) {
  const double e =
      std::sqrt(p1.Mag2() + m1 * m1) + std::sqrt(p2.Mag2() + m2 * m2);
  const double m2tot = e * e - (p1 + p2).Mag2();
  return m2tot > 0. ? std::sqrt(m2tot) : 0.;
}
inline double mass(const TVector3 &p1, double m1, const TVector3 &p2, double m2,
                   const TVector3 &p3, double m3) {
  const double e = std::sqrt(p1.Mag2() + m1 * m1) +
                   std::sqrt(p2.Mag2() + m2 * m2) +
                   std::sqrt(p3.Mag2() + m3 * m3);
  const double m2tot = e * e - (p1 + p2 + p3).Mag2();
  return m2tot > 0. ? std::sqrt(m2tot) : 0.;
}

// v^T C v for a 3x3 symmetric matrix
inline double quad(const TMatrixDSym &c, const TVector3 &v) {
  double s = 0.;
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j)
      s += v[i] * c(i, j) * v[j];
  return s;
}

// Positive-definiteness test (plain Cholesky; TDecompChol prints an error on
// failure)
inline bool posDef(const TMatrixDSym &m) {
  const int n = m.GetNrows();
  std::vector<double> l(n * n, 0.);
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j <= i; ++j) {
      double s = m(i, j);
      for (int k = 0; k < j; ++k)
        s -= l[i * n + k] * l[j * n + k];
      if (i == j) {
        if (!(s > 0.))
          return false;
        l[i * n + i] = std::sqrt(s);
      } else {
        l[i * n + j] = s / l[j * n + j];
      }
    }
  }
  return true;
}

inline bool finite(const TVectorD &v) {
  for (int i = 0; i < v.GetNrows(); ++i)
    if (!std::isfinite(v[i]))
      return false;
  return true;
}

// Charged tracks of the event, with parameters ready for the vertex fitter
inline std::vector<Trk>
makeTracks(const ROOT::VecOps::RVec<edm4hep::ReconstructedParticleData> &rps,
           const ROOT::VecOps::RVec<edm4hep::TrackState> &tracks,
           const ROOT::VecOps::RVec<int> &muons,
           const ROOT::VecOps::RVec<int> &electrons) {
  const Config &c = cfg();
  std::vector<Trk> out;
  out.reserve(tracks.size());
  for (std::size_t i = 0; i < rps.size(); ++i) {
    const auto &rp = rps[i];
    if (rp.charge == 0.f || rp.tracks_begin >= tracks.size())
      continue;
    edm4hep::TrackState ts = tracks[rp.tracks_begin];
    if (ts.omega == 0.f)
      continue;
    Trk t;
    t.rp = static_cast<int>(i);
    t.tk = static_cast<int>(rp.tracks_begin);
    t.q = rp.charge > 0 ? 1 : -1;
    t.par.ResizeTo(5);
    t.cov.ResizeTo(5, 5);
    t.par = FCCAnalyses::VertexingUtils::get_trackParam(ts, true);
    t.cov = FCCAnalyses::VertexingUtils::get_trackCov(ts, true);
    // the fitter returns NaN (and is very noisy) for non positive-definite
    // covariance matrices: drop such tracks here
    if (!finite(t.par) || !posDef(t.cov)) {
      // An all-zero covariance means the file was written with an older EDM4hep
      // than the one in use and ROOT could not convert TrackState::covMatrix
      // ("Cannot convert edm4hep::TrackState::covMatrix ... skip element").
      // No vertex can be fitted in that case: say so once instead of silently
      // returning no candidates.
      static std::atomic<bool> warned{false};
      if (t.cov(0, 0) == 0. && t.cov(3, 3) == 0. && !warned.exchange(true))
        std::cerr << "\n*** B2DlNu: track covariance matrices are empty. This "
                     "EDM4hep version "
                     "cannot read the track covariances of this sample, so no "
                     "vertex can be "
                     "fitted and no candidates will be found.\n*** For "
                     "winter2023 / spring2021 "
                     "samples use the pre-edm4hep1 branch of FCCAnalyses with "
                     "the key4hep "
                     "2024-03-10 release.\n"
                  << std::endl;
      continue;
    }
    // pT [GeV] = 0.2998e-3 * B [T] / |omega| [1/mm]
    const double pt =
        0.299792458e-3 * c.Bz / std::abs(static_cast<double>(ts.omega));
    t.p.SetXYZ(pt * std::cos(ts.phi), pt * std::sin(ts.phi), pt * ts.tanLambda);
    if (std::find(muons.begin(), muons.end(), t.rp) != muons.end())
      t.lep = 13;
    else if (std::find(electrons.begin(), electrons.end(), t.rp) !=
             electrons.end())
      t.lep = 11;
    out.push_back(std::move(t));
  }
  return out;
}

// RAII helper: VertexFit copies its inputs, it only needs arrays of pointers
struct FitInput {
  std::vector<TVectorD *> par;
  std::vector<TMatrixDSym *> cov;
  void add(const TVectorD &p, const TMatrixDSym &c) {
    par.push_back(const_cast<TVectorD *>(&p));
    cov.push_back(const_cast<TMatrixDSym *>(&c));
  }
};

inline PrimaryVertex fitPV(const std::vector<Trk> &trks) {
  const Config &c = cfg();
  PrimaryVertex pv;
  if (trks.size() < 2)
    return pv;

  FitInput in;
  std::vector<int> alive;
  for (int pass = 0; pass < 2 && alive.size() < 2; ++pass) {
    in = FitInput();
    alive.clear();
    for (std::size_t i = 0; i < trks.size(); ++i) {
      if (pass == 0 && c.pv_d0SigMax > 0.) {
        // d0 w.r.t. the beam line; the beam spot contributes to its spread
        const double phi = trks[i].par[1];
        const double d =
            trks[i].par[0] - (-c.bs_x * std::sin(phi) + c.bs_y * std::cos(phi));
        const double var = trks[i].cov(0, 0) +
                           std::pow(c.bs_sx * std::sin(phi), 2) +
                           std::pow(c.bs_sy * std::cos(phi), 2);
        if (d * d > c.pv_d0SigMax * c.pv_d0SigMax * var)
          continue;
      }
      in.add(trks[i].par, trks[i].cov);
      alive.push_back(static_cast<int>(i));
    }
  }
  VertexFit fit(static_cast<int>(alive.size()), in.par.data(), in.cov.data());
  TVectorD bs(3);
  bs[0] = c.bs_x;
  bs[1] = c.bs_y;
  bs[2] = c.bs_z;
  TMatrixDSym bsCov(3);
  bsCov(0, 0) = c.bs_sx * c.bs_sx;
  bsCov(1, 1) = c.bs_sy * c.bs_sy;
  bsCov(2, 2) = c.bs_sz * c.bs_sz;
  fit.AddVtxConstraint(bs, bsCov);

  TVectorD x = fit.GetVtx();
  while (fit.GetNtrk() > 2) {
    TVectorD chi2 = fit.GetVtxChi2List();
    int worst = 0;
    for (int i = 1; i < fit.GetNtrk(); ++i)
      if (!(chi2[i] <= chi2[worst]))
        worst = i;
    if (chi2[worst] < c.pv_chi2Max)
      break;
    fit.RemoveTrk(worst);
    alive.erase(alive.begin() + worst);
    x = fit.GetVtx();
  }
  if (!finite(x))
    return pv;
  const TMatrixDSym cov = fit.GetVtxCov();
  pv.ok = true;
  pv.x = x[0];
  pv.y = x[1];
  pv.z = x[2];
  pv.cov[0] = cov(0, 0);
  pv.cov[1] = cov(1, 0);
  pv.cov[2] = cov(1, 1);
  pv.cov[3] = cov(2, 0);
  pv.cov[4] = cov(2, 1);
  pv.cov[5] = cov(2, 2);
  pv.chi2 = fit.GetVtxChi2();
  pv.ntracks = fit.GetNtrk();
  for (int i : alive)
    pv.tracks.push_back(trks[i].tk);
  return pv;
}

// chi2 of the transverse impact parameter of a track w.r.t. a point.
// Linearised: the track is a straight line near its perigee, which is exact to
// O(d^2 * curvature) and more than enough for a discriminating variable.
inline double ipChi2(const Trk &t, const PrimaryVertex &pv) {
  const double phi = t.par[1];
  // signed transverse distance of the PV from the track, in the Delphes D
  // convention
  const double d = t.par[0] - (-pv.x * std::sin(phi) + pv.y * std::cos(phi));
  const double varPV = std::sin(phi) * std::sin(phi) * pv.cov[0] -
                       2. * std::sin(phi) * std::cos(phi) * pv.cov[1] +
                       std::cos(phi) * std::cos(phi) * pv.cov[2];
  const double var = t.cov(0, 0) + varPV;
  return var > 0. ? d * d / var : -1.;
}

} // namespace detail

// ============================================================================
//  Primary vertex (not seeded from MC)
// ============================================================================
inline PrimaryVertex
primaryVertex(const ROOT::VecOps::RVec<edm4hep::ReconstructedParticleData> &rps,
              const ROOT::VecOps::RVec<edm4hep::TrackState> &tracks) {
  const ROOT::VecOps::RVec<int> none;
  return detail::fitPV(detail::makeTracks(rps, tracks, none, none));
}

// ============================================================================
//  B -> D l nu candidates
//     muons / electrons : indices of the reco leptons in ReconstructedParticles
//                         (the "Muon#0.index" / "Electron#0.index" branches)
// ============================================================================
inline ROOT::VecOps::RVec<Cand> buildCandidates(
    const ROOT::VecOps::RVec<edm4hep::ReconstructedParticleData> &rps,
    const ROOT::VecOps::RVec<edm4hep::TrackState> &tracks,
    const ROOT::VecOps::RVec<int> &muons,
    const ROOT::VecOps::RVec<int> &electrons, const PrimaryVertex &pv) {
  using namespace detail;
  const Config &c = cfg();
  ROOT::VecOps::RVec<Cand> out;
  if (!pv.ok)
    return out;

  const std::vector<Trk> trks = makeTracks(rps, tracks, muons, electrons);

  const TVector3 xPV(pv.x, pv.y, pv.z);
  TMatrixDSym covPV(3);
  covPV(0, 0) = pv.cov[0];
  covPV(1, 0) = covPV(0, 1) = pv.cov[1];
  covPV(1, 1) = pv.cov[2];
  covPV(2, 0) = covPV(0, 2) = pv.cov[3];
  covPV(2, 1) = covPV(1, 2) = pv.cov[4];
  covPV(2, 2) = pv.cov[5];

  for (std::size_t il = 0; il < trks.size(); ++il) {
    const Trk &lep = trks[il];
    if (lep.lep == 0 || lep.p.Mag() < c.lep_pMin)
      continue;
    const TVector3 lepDir = lep.p.Unit();

    // hadron candidates around this lepton
    std::vector<int> had;
    for (std::size_t i = 0; i < trks.size(); ++i) {
      if (i == il)
        continue;
      const Trk &t = trks[i];
      if (c.had_vetoLeptons && t.lep != 0)
        continue;
      if (t.p.Mag() < c.had_pMin)
        continue;
      if (t.p.Dot(lepDir) < c.had_cosMin * t.p.Mag())
        continue;
      had.push_back(static_cast<int>(i));
    }
    const int nh = static_cast<int>(had.size());

    for (int a = 0; a < nh - 2; ++a) {
      for (int b = a + 1; b < nh - 1; ++b) {
        for (int d = b + 1; d < nh; ++d) {
          const int q = trks[had[a]].q + trks[had[b]].q + trks[had[d]].q;
          if (std::abs(q) != 1)
            continue;
          if (!c.keepWrongSign && q * lep.q > 0)
            continue;

          // order: o = opposite-sign track, s1, s2 = same-sign tracks
          int idx[3] = {had[a], had[b], had[d]};
          if (trks[idx[1]].q != q)
            std::swap(idx[0], idx[1]);
          else if (trks[idx[2]].q != q)
            std::swap(idx[0], idx[2]);
          const Trk &o = trks[idx[0]];
          const Trk &s1 = trks[idx[1]];
          const Trk &s2 = trks[idx[2]];

          if ((o.p + s1.p + s2.p).Mag() < c.D_pMin)
            continue;

          // ---- cheap pre-fit mass windows (perigee momenta)
          const bool preDp = std::abs(mass(o.p, kMK, s1.p, kMpi, s2.p, kMpi) -
                                      kMDp) < c.D_mWinPre;
          const bool preDs1 = std::abs(mass(o.p, kMK, s1.p, kMK, s2.p, kMpi) -
                                       kMDs) < c.D_mWinPre;
          const bool preDs2 = std::abs(mass(o.p, kMK, s2.p, kMK, s1.p, kMpi) -
                                       kMDs) < c.D_mWinPre;
          if (!preDp && !preDs1 && !preDs2)
            continue;

          // ---- D vertex
          FitInput inD;
          inD.add(o.par, o.cov);
          inD.add(s1.par, s1.cov);
          inD.add(s2.par, s2.cov);
          VertexFit fitD(3, inD.par.data(), inD.cov.data());
          const TVectorD xDv = fitD.GetVtx();
          const double chi2D = fitD.GetVtxChi2();
          if (!finite(xDv) || !(chi2D >= 0. && chi2D < c.D_chi2Max))
            continue;
          VertexMore moreD(&fitD, true);
          const TVector3 pO = moreD.GetMomentum(0);
          const TVector3 pS1 = moreD.GetMomentum(1);
          const TVector3 pS2 = moreD.GetMomentum(2);

          const double mKpipi = mass(pO, kMK, pS1, kMpi, pS2, kMpi);
          const double mKKpi1 = mass(pO, kMK, pS1, kMK, pS2, kMpi);
          const double mKKpi2 = mass(pO, kMK, pS2, kMK, pS1, kMpi);
          const bool okDp = preDp && std::abs(mKpipi - kMDp) < c.D_mWin;
          const bool okDs1 = preDs1 && std::abs(mKKpi1 - kMDs) < c.D_mWin;
          const bool okDs2 = preDs2 && std::abs(mKKpi2 - kMDs) < c.D_mWin;
          if (!okDp && !okDs1 && !okDs2)
            continue;

          // ---- B vertex: D pseudo-track + lepton
          const TVectorD parD = moreD.GetVpar();
          const TMatrixDSym covD = moreD.GetVcov();
          if (!finite(parD) || !posDef(covD))
            continue;
          FitInput inB;
          inB.add(parD, covD);
          inB.add(lep.par, lep.cov);
          VertexFit fitB(2, inB.par.data(), inB.cov.data());
          const TVectorD xBv = fitB.GetVtx();
          const double chi2B = fitB.GetVtxChi2();
          if (!finite(xBv) || !(chi2B >= 0. && chi2B < c.B_chi2Max))
            continue;
          VertexMore moreB(&fitB, true);
          const TVector3 pD = moreB.GetMomentum(0);
          const TVector3 pL = moreB.GetMomentum(1);

          const TVector3 xD(xDv[0], xDv[1], xDv[2]);
          const TVector3 xB(xBv[0], xBv[1], xBv[2]);
          const TMatrixDSym covXD = fitD.GetVtxCov();
          const TMatrixDSym covXB = fitB.GetVtxCov();

          // flight distances
          const TVector3 flB = xB - xPV;
          const double fdB = flB.Mag();
          if (!(fdB > 0.))
            continue;
          const TVector3 dirB = flB.Unit();
          const double fdBErr =
              std::sqrt(std::max(0., quad(covXB, dirB) + quad(covPV, dirB)));
          if (!(fdBErr > 0.) || fdB / fdBErr < c.B_fdSigMin)
            continue;
          const TVector3 dirD = pD.Unit();
          const double fdD = (xD - xB).Dot(dirD);
          // (the two vertices are correlated through the D; ignored here)
          const double fdDErr =
              std::sqrt(std::max(0., quad(covXD, dirD) + quad(covXB, dirD)));
          if (!(fdDErr > 0.) || fdD / fdDErr < c.D_fdSigMin)
            continue;

          const TVector3 pVis = pD + pL;
          if (pVis.Unit().Dot(dirB) < c.B_cosPointMin)
            continue;
          const double mLep = lep.lep == 13 ? kMmu : kMe;

          for (int hyp = 0; hyp < 3; ++hyp) {
            if ((hyp == 0 && !okDp) || (hyp == 1 && !okDs1) ||
                (hyp == 2 && !okDs2))
              continue;
            const double mDpdg = hyp == 0 ? kMDp : kMDs;
            const double mB = mass(pD, mDpdg, pL, mLep);
            if (mB < c.B_mMin || mB > c.B_mMax)
              continue;

            // h1 = same-sign kaon for Ds; for D+ the two pions keep their order
            const Trk &h1 = hyp == 2 ? s2 : s1;
            const Trk &h2 = hyp == 2 ? s1 : s2;
            const TVector3 &p1 = hyp == 2 ? pS2 : pS1;
            const TVector3 &p2 = hyp == 2 ? pS1 : pS2;

            Cand k;
            k.D_hyp = hyp == 0 ? 411 : 431;
            k.D_q = q;
            k.lep_q = lep.q;
            k.lep_type = lep.lep;
            k.rightSign = q * lep.q < 0 ? 1 : 0;
            k.h0_idx = o.rp;
            k.h1_idx = h1.rp;
            k.h2_idx = h2.rp;
            k.lep_idx = lep.rp;

            k.D_m = hyp == 0 ? mKpipi : (hyp == 1 ? mKKpi1 : mKKpi2);
            k.D_mKpipi = mKpipi;
            k.D_mKKpi = hyp == 2 ? mKKpi2 : mKKpi1;
            k.D_mKKpi_swap = hyp == 2 ? mKKpi1 : mKKpi2;
            k.D_mKK = mass(pO, kMK, p1, kMK);
            k.D_mKpi = mass(pO, kMK, p2, kMpi);
            k.D_chi2 = chi2D;
            k.D_x = xD.X();
            k.D_y = xD.Y();
            k.D_z = xD.Z();
            k.D_px = pD.X();
            k.D_py = pD.Y();
            k.D_pz = pD.Z();
            k.D_p = pD.Mag();
            k.D_fd = fdD;
            k.D_fdErr = fdDErr;
            k.D_fdPV = (xD - xPV).Mag();

            k.h0_p = pO.Mag();
            k.h1_p = p1.Mag();
            k.h2_p = p2.Mag();
            k.h0_ipChi2 = ipChi2(o, pv);
            k.h1_ipChi2 = ipChi2(h1, pv);
            k.h2_ipChi2 = ipChi2(h2, pv);

            k.lep_px = pL.X();
            k.lep_py = pL.Y();
            k.lep_pz = pL.Z();
            k.lep_p = pL.Mag();
            k.lep_ipChi2 = ipChi2(lep, pv);

            k.B_chi2 = chi2B;
            k.B_x = xB.X();
            k.B_y = xB.Y();
            k.B_z = xB.Z();
            k.B_m = mB;
            const double pT = pVis.Perp(dirB);
            k.B_mCorr = std::sqrt(mB * mB + pT * pT) + pT;
            k.B_px = pVis.X();
            k.B_py = pVis.Y();
            k.B_pz = pVis.Z();
            k.B_p = pVis.Mag();
            k.B_fd = fdB;
            k.B_fdErr = fdBErr;
            k.B_cosPoint = pVis.Unit().Dot(dirB);
            out.push_back(k);
          }
        }
      }
    }
  }
  return out;
}

// ============================================================================
//  MC truth labels for the candidates (diagnostics only)
//     recind, mcind : MCRecoAssociations#0.index, MCRecoAssociations#1.index
//     parents       : Particle#0.index
//     daughters     : Particle#1.index
// ============================================================================
namespace detail {
inline bool isHadron(int pdg) {
  const int a = std::abs(pdg);
  return a > 100 && (a / 10) % 10 != 0;
}
inline bool hasQuark(int pdg, int flav) {
  if (!isHadron(pdg))
    return false;
  const int a = std::abs(pdg);
  return (a / 10) % 10 == flav || (a / 100) % 10 == flav ||
         (a / 1000) % 10 == flav;
}
inline bool isLongLived(int pdg) {
  const int a = std::abs(pdg);
  return a == 310 || a == 130 || a == 3122 || a == 3112 || a == 3222 ||
         a == 3312 || a == 3322 || a == 3334 || a == 211 || a == 321 || a == 13;
}
template <typename MC>
int mother(int i, const MC &mc, const ROOT::VecOps::RVec<int> &parents) {
  if (i < 0 || i >= static_cast<int>(mc.size()))
    return -1;
  const auto &p = mc[i];
  if (p.parents_end <= p.parents_begin || p.parents_begin >= parents.size())
    return -1;
  return parents[p.parents_begin];
}
// first heavy-flavour (b or c) hadron above particle i; -1 if a long-lived
// particle or a non-hadron is met first
template <typename MC>
int heavyAncestor(int i, const MC &mc, const ROOT::VecOps::RVec<int> &parents) {
  int m = mother(i, mc, parents);
  int guard = 0;
  while (m >= 0 && guard++ < 50) {
    const int pdg = mc[m].PDG;
    if (hasQuark(pdg, 5) || hasQuark(pdg, 4))
      return m;
    if (!isHadron(pdg) || isLongLived(pdg))
      return -1;
    m = mother(m, mc, parents);
  }
  return -1;
}
// first b hadron above particle i (through any number of charm states)
template <typename MC>
int bAncestor(int i, const MC &mc, const ROOT::VecOps::RVec<int> &parents) {
  int m = mother(i, mc, parents);
  int guard = 0;
  while (m >= 0 && guard++ < 50) {
    const int pdg = mc[m].PDG;
    if (hasQuark(pdg, 5))
      return m;
    if (!isHadron(pdg) && std::abs(pdg) != 15)
      return -1;
    m = mother(m, mc, parents);
  }
  return -1;
}
// number of stable descendants, not counting photons from radiation off leptons
// etc.
template <typename MC>
int nStable(int i, const MC &mc, const ROOT::VecOps::RVec<int> &daughters,
            int depth = 0) {
  const auto &p = mc[i];
  if (p.daughters_end <= p.daughters_begin || isLongLived(p.PDG) || depth > 20)
    return 1;
  int n = 0;
  for (unsigned d = p.daughters_begin;
       d < p.daughters_end && d < daughters.size(); ++d)
    n += nStable(daughters[d], mc, daughters, depth + 1);
  return n;
}
} // namespace detail

inline ROOT::VecOps::RVec<Truth>
truthMatch(const ROOT::VecOps::RVec<Cand> &cands,
           const ROOT::VecOps::RVec<int> &recind,
           const ROOT::VecOps::RVec<int> &mcind,
           const ROOT::VecOps::RVec<edm4hep::ReconstructedParticleData> &rps,
           const ROOT::VecOps::RVec<edm4hep::MCParticleData> &mc,
           const ROOT::VecOps::RVec<int> &parents,
           const ROOT::VecOps::RVec<int> &daughters) {
  using namespace detail;
  ROOT::VecOps::RVec<Truth> out;
  out.reserve(cands.size());
  if (cands.empty())
    return out;

  std::vector<int> rp2mc(rps.size(), -1);
  for (std::size_t i = 0; i < recind.size() && i < mcind.size(); ++i)
    if (recind[i] >= 0 && recind[i] < static_cast<int>(rps.size()) &&
        mcind[i] >= 0 && mcind[i] < static_cast<int>(mc.size()))
      rp2mc[recind[i]] = mcind[i];

  for (const auto &k : cands) {
    Truth t;
    const int m0 = rp2mc[k.h0_idx], m1 = rp2mc[k.h1_idx], m2 = rp2mc[k.h2_idx],
              ml = rp2mc[k.lep_idx];
    if (m0 >= 0)
      t.h0_pdg = mc[m0].PDG;
    if (m1 >= 0)
      t.h1_pdg = mc[m1].PDG;
    if (m2 >= 0)
      t.h2_pdg = mc[m2].PDG;
    if (ml >= 0) {
      t.lep_pdg = mc[ml].PDG;
      const int mm = mother(ml, mc, parents);
      if (mm >= 0)
        t.lep_motherPdg = mc[mm].PDG;
    }
    const int a0 = heavyAncestor(m0, mc, parents);
    const int a1 = heavyAncestor(m1, mc, parents);
    const int a2 = heavyAncestor(m2, mc, parents);
    if (a0 >= 0 && a0 == a1 && a0 == a2) {
      t.D_pdg = mc[a0].PDG;
      t.D_idx = a0;
      t.D_nDau = nStable(a0, mc, daughters);
      const int dm = mother(a0, mc, parents);
      if (dm >= 0)
        t.D_motherPdg = mc[dm].PDG;
      const bool ids = std::abs(t.h0_pdg) == 321 &&
                       std::abs(t.h1_pdg) == (k.D_hyp == 411 ? 211 : 321) &&
                       std::abs(t.h2_pdg) == 211;
      t.D_hypOK = (ids && std::abs(t.D_pdg) == k.D_hyp) ? 1 : 0;
      const int b = bAncestor(a0, mc, parents);
      if (b >= 0) {
        t.B_pdg = mc[b].PDG;
        t.B_idx = b;
        if (ml >= 0) {
          t.lep_fromSameB = bAncestor(ml, mc, parents) == b ? 1 : 0;
          t.lep_directFromB = mother(ml, mc, parents) == b ? 1 : 0;
        }
      }
    }
    const bool isLep = std::abs(t.lep_pdg) == k.lep_type;
    if (!t.D_hypOK)
      t.cat = 0;
    else if (!isLep || !t.lep_fromSameB)
      t.cat = 1;
    else if (!t.lep_directFromB)
      t.cat = 2;
    else
      t.cat = 3;
    out.push_back(t);
  }
  return out;
}

} // namespace B2DlNu

#endif
