"""
FCCAnalyses script: B0 -> D- l+ nu and Bs0 -> Ds- l+ nu candidates (l = mu, e; + c.c.)
in inclusive Z -> bb IDEA Delphes samples.

    D-  -> K+ pi- pi-          Ds- -> K+ K- pi-

Run with e.g.

    fccanalysis run analysis_B2DlNu.py --test --nevents 5000 --output test.root

Nothing in the selection uses MC truth: no MC-seeded vertices and no truth
hadron PID.  The candidate building lives in B2DlNu_functions.h (same directory),
where the method is described.  All cuts are in the `cuts` dictionary below.

Output: one entry per event with >= 1 candidate; `Cand_*` branches are vectors
with one element per candidate, `True_*` (optional) are the matching MC-truth
labels, to be used for studies only.
"""
import os

import ROOT

# ----------------------------------------------------------------------------
#  FCCAnalyses steering
# ----------------------------------------------------------------------------
# Mandatory: list of processes
processList = {
    "p8_ee_Zbb_ecm91": {"fraction": 1, "chunks": 440},
    "p8_ee_Zcc_ecm91": {"fraction": 1, "chunks": 440},
    # "p8_ee_Zss_ecm91": {"fraction": 1, "chunks": 440},
    # "p8_ee_Zuds_ecm91": {"fraction": 1, "chunks": 440},
}

# Mandatory: production tag, points to the yaml files with the sample statistics
prodTag = "FCCee/winter2023/IDEA/"

# Optional
outputDir = "/r02/lhcb/mkenzie/fcc/ASL_tuples_wPID"
nCPUS = 8
runBatch = True

# Optional: file used with --test
testFile = "root://eospublic.cern.ch//eos/experiment/fcc/ee/generation/DelphesEvents/winter2023/IDEA/p8_ee_Zbb_ecm91/events_199887145.root"

# Store MC-truth labels for the candidates (never used in the selection)
doTruth = True

# Drop the harmless "RegInv: null determinant" lines the Delphes vertex fitter
# prints on stdout (everything else printed there is left untouched)
silenceFitterWarnings = True

# ----------------------------------------------------------------------------
#  Selection.  Names are the members of B2DlNu::Config (B2DlNu_functions.h).
#  Lengths in mm, momenta and masses in GeV.
# ----------------------------------------------------------------------------
cuts = {
    # beam spot (winter2023 Z pole), used as a constraint in the PV fit
    "bs_sx": 5.96e-3, "bs_sy": 23.8e-6, "bs_sz": 0.397,
    "pv_chi2Max": 25.0,      # max chi2 contribution of a track to the PV
    "pv_d0SigMax": 3.0,      # prompt-track preselection for the PV (<= 0: off, ~8x slower)
    # lepton: Delphes reco muon / electron
    "lep_pMin": 2.0,
    # D daughters
    "had_pMin": 0.5,
    "had_cosMin": 0.5,       # cos(angle) between each hadron and the lepton
    "had_vetoLeptons": True,  # reco e / mu are not used as D daughters
    # D candidate
    "D_pMin": 5.0,
    "D_mWinPre": 0.060,      # pre-fit mass window (before any vertex fit)
    "D_mWin": 0.030,         # mass window at the fitted vertex; resolution is 1-2 MeV
    "D_chi2Max": 15.0,       # 3-track vertex chi2 (3 dof)
    "D_fdSigMin": 0.0,       # D vertex downstream of the B vertex
    # B candidate
    "B_chi2Max": 10.0,       # D + lepton vertex chi2 (1 dof)
    "B_mMin": 2.5,           # visible mass m(D l)
    "B_mMax": 5.5,
    "B_fdSigMin": 3.0,       # PV -> B vertex flight-distance significance
    "B_cosPointMin": 0.98,   # visible momentum vs flight direction
    "keepWrongSign": True,   # keep D+ l+ combinations too (Cand_rightSign == 0)
}

# ----------------------------------------------------------------------------
#  Load the candidate builder and pass it the cuts
# ----------------------------------------------------------------------------
# NB: in batch mode give the absolute path of the directory holding the header.
headerDir = os.path.dirname(os.path.abspath(__file__))
if not ROOT.gInterpreter.Declare(f'#include "{headerDir}/B2DlNu_functions.h"'):
    raise RuntimeError(f"could not load {headerDir}/B2DlNu_functions.h")

if silenceFitterWarnings:
    ROOT.B2DlNu.silenceFitter()

_cfg = ROOT.B2DlNu.cfg()
for _name, _value in cuts.items():
    if not hasattr(_cfg, _name):
        raise KeyError(f"unknown cut '{_name}'")
    setattr(_cfg, _name, _value)

# members of B2DlNu::Cand and B2DlNu::Truth written to the output tree
candBranches = [
    "D_hyp", "D_q", "lep_q", "lep_type", "rightSign",
    "h0_idx", "h1_idx", "h2_idx", "lep_idx",
    "D_m", "D_mKpipi", "D_mKKpi", "D_mKKpi_swap", "D_mKK", "D_mKpi", "D_chi2",
    "D_x", "D_y", "D_z", "D_px", "D_py", "D_pz", "D_p", "D_fd", "D_fdErr", "D_fdPV",
    "h0_p", "h1_p", "h2_p", "h0_ipChi2", "h1_ipChi2", "h2_ipChi2",
    "lep_px", "lep_py", "lep_pz", "lep_p", "lep_ipChi2",
    "B_chi2", "B_x", "B_y", "B_z", "B_m", "B_mCorr",
    "B_px", "B_py", "B_pz", "B_p", "B_fd", "B_fdErr", "B_cosPoint",
]
# per-track PID inputs stored for each leg of the candidate, as Cand_<leg>_<name>:
#   dNdx   drift-chamber cluster density [clusters / mm]
#   tof    time of flight, track origin -> calorimeter face [ps]
#   L      track path length over which tof is measured [mm]
#   theta  polar angle of the track [rad]
# (-1 where a quantity is not available.)  Not used in the selection.
pidLegs = ["h0", "h1", "h2", "lep"]
pidBranches = {"dNdx": "Trk_dNdx", "tof": "Trk_tof", "L": "Trk_L", "theta": "Trk_theta"}

truthBranches = [
    "h0_pdg", "h1_pdg", "h2_pdg", "lep_pdg",
    "D_pdg", "D_idx", "D_nDau", "D_hypOK", "D_motherPdg", "B_pdg", "B_idx",
    "lep_motherPdg", "lep_fromSameB", "lep_directFromB", "cat",
]


# Mandatory: RDFanalysis class where the user defines the operations on the TTree
class RDFanalysis():

    # ________________________________________________________________________
    def analysers(df):
        df2 = (
            df
            # reco leptons: indices in ReconstructedParticles
            .Alias("Muon0", "Muon#0.index")
            .Alias("Electron0", "Electron#0.index")

            .Define("EVT_ID", "rdfentry_")

            # primary vertex: all tracks + beam-spot constraint, not seeded
            .Define("PV", "B2DlNu::primaryVertex(ReconstructedParticles, EFlowTrack_1)")
            .Filter("PV.ok")
            .Define("PV_x", "PV.x")
            .Define("PV_y", "PV.y")
            .Define("PV_z", "PV.z")
            .Define("PV_ntracks", "PV.ntracks")
            .Define("PV_chi2", "PV.chi2")

            # B -> D l nu candidates
            .Define("Cands", "B2DlNu::buildCandidates(ReconstructedParticles, EFlowTrack_1, "
                             "Muon0, Electron0, PV)")
            .Define("Cand_n", "int(Cands.size())")
            .Filter("Cand_n > 0")
        )
        for name in candBranches:
            df2 = df2.Define(f"Cand_{name}", f"B2DlNu::get(Cands, &B2DlNu::Cand::{name})")

        # dN/dx and time of flight.  The Trk_* columns hold one value per track of
        # the event (they are only intermediate and are not written out); the
        # Cand_<leg>_* branches are those values for the tracks of each candidate.
        columns = {str(c) for c in df2.GetColumnNames()}
        if "EFlowTrack_2" in columns:
            # winter2023: one edm4hep::Quantity per track
            df2 = df2.Define("Trk_dNdx", "B2DlNu::trackDNdx(EFlowTrack_2, EFlowTrack.size())")
        elif "EFlowTrack_dNdx" in columns:
            # later productions: RecDqdx collection linked to the tracks
            df2 = (
                df2
                .Define("Trk_index", "ROOT::VecOps::RVec<int> v(EFlowTrack.size()); "
                                     "for (std::size_t i = 0; i < v.size(); ++i) v[i] = i; return v;")
                .Define("Trk_dNdxHandler", "FCCAnalyses::TrackUtils::createTrackDqdxHandler("
                                           "EFlowTrack_dNdx, _EFlowTrack_dNdx_track.index)")
                .Define("Trk_dNdx", "FCCAnalyses::ReconstructedTrack::tracks_dNdx("
                                    "Trk_index, EFlowTrack, Trk_dNdxHandler)")
            )
        else:
            raise RuntimeError("no dN/dx collection found (looked for EFlowTrack_2 and "
                               "EFlowTrack_dNdx); track-related columns in this sample: "
                               + ", ".join(sorted(c for c in columns
                                                  if c.startswith(("EFlowTrack", "_EFlowTrack", "TrackerHits"))
                                                  and "." not in c)))
        df2 = (
            df2
            .Define("Trk_tof", "B2DlNu::trackFlightTime(EFlowTrack, TrackerHits)")
            .Define("Trk_L", "ROOT::VecOps::RVec<float>(EFlowTrack_L.begin(), EFlowTrack_L.end())")
            .Define("Trk_theta", "B2DlNu::trackTheta(EFlowTrack_1)")
        )
        for leg in pidLegs:
            for name, column in pidBranches.items():
                df2 = df2.Define(f"Cand_{leg}_{name}",
                                 f"B2DlNu::legValue(Cands, &B2DlNu::Cand::{leg}_idx, "
                                 f"ReconstructedParticles, {column})")

        if doTruth:
            df2 = (
                df2
                .Alias("MCRecoAssociationsRec", "MCRecoAssociations#0.index")
                .Alias("MCRecoAssociationsGen", "MCRecoAssociations#1.index")
                .Alias("ParticleParents", "Particle#0.index")
                .Alias("ParticleChildren", "Particle#1.index")
                .Define("CandTruth", "B2DlNu::truthMatch(Cands, MCRecoAssociationsRec, "
                                     "MCRecoAssociationsGen, ReconstructedParticles, Particle, "
                                     "ParticleParents, ParticleChildren)")
            )
            for name in truthBranches:
                df2 = df2.Define(f"True_{name}",
                                 f"B2DlNu::get(CandTruth, &B2DlNu::Truth::{name})")
        return df2

    # ________________________________________________________________________
    def output():
        branchList = ["EVT_ID", "PV_x", "PV_y", "PV_z", "PV_ntracks", "PV_chi2", "Cand_n"]
        branchList += [f"Cand_{name}" for name in candBranches]
        branchList += [f"Cand_{leg}_{name}" for leg in pidLegs for name in pidBranches]
        if doTruth:
            branchList += [f"True_{name}" for name in truthBranches]
        return branchList
