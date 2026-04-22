// -*- mode: C++; c-file-style: "cc-mode" -*-
//*************************************************************************
// DESCRIPTION: Verilator: Duplicate work so that parallel scheduling is
//              more efficient
//
// Code available from: https://verilator.org
//
//*************************************************************************
//
// Copyright 2003-2026 by Wilson Snyder. This program is free software; you
// can redistribute it and/or modify it under the terms of either the GNU
// Lesser General Public License Version 3 or the Perl Artistic License
// Version 2.0.
// SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0
//
// Written by Thomas Vandeputte
//
//*************************************************************************
// V3Hypergraph's Transformations:
//
// Generate an ordering graph of the NBA region (this is parallelized in mtasks)
// Compute a hypergraph of this ordering graph as a proxy problem
// Compute a partitioning of this hypergraph corresponding to the number of threads requested
// Duplicate Ast nodes in the netlist according to the cut.
//
//
//*************************************************************************

#include "V3PchAstNoMT.h"  // VL_MT_DISABLED_CODE_UNIT
#include "V3OrderHypergraph.h"

#include "V3OrderHypergraph.h"

#include "V3Const.h"
#include "V3Graph.h"

#include <unordered_map>

VL_DEFINE_DEBUG_FUNCTIONS;

//***** See below for main transformation engine

//######################################################################


//######################################################################
// Hypergraph class functions

void V3OrderHyperGraph::repcut(AstNetlist* nodep) {
    UINFO(2, __FUNCTION__ << ":");
    UINFO(2, "Hello from V3OrderHyperGraph.cpp");
    V3Global::dumpCheckGlobalTree("hypergraph", 0, dumpTreeEitherLevel() >= 3);
}
