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

#include "V3EmitV.h"
#include "V3Const.h"
#include "V3Error.h"
#include "V3Graph.h"
#include "V3OrderGraph.h"
#include "V3GraphStream.h"
#include "V3OrderHyperMoveGraph.h"
#include "V3Sched.h"
#include "V3SenTree.h"
#include "V3File.h"
#include "V3InstrCount.h"
#include "V3AstUserAllocator.h"
#include "V3Ast.h"

#include <memory>
#include <string>
#include <set>
#include <unordered_set>
#include <unordered_map>

#include <mtkahypar.h>

VL_DEFINE_DEBUG_FUNCTIONS;


class DSU {
public:
    uint32_t find(uint32_t x) {
        auto it = parent.find(x);

        if (it == parent.end()) {
            parent[x] = x;
            rank[x] = 0;
            return x;
        }

        if (it->second != x)
            it->second = find(it->second);

        return it->second;
    }

    void unite(uint32_t a, uint32_t b) {
        a = find(a);
        b = find(b);

        if (a == b)
            return;

        if (rank[a] < rank[b])
            std::swap(a, b);

        parent[b] = a;

        if (rank[a] == rank[b])
            ++rank[a];
    }

private:
    std::unordered_map<uint32_t, uint32_t> parent;
    std::unordered_map<uint32_t, uint32_t> rank;
};

void mergeGroups(
    std::vector<std::unique_ptr<std::unordered_set<uint32_t>>>& fixedGroups)
{
    DSU dsu;

    //
    // Union all elements appearing in the same set
    //
    for (const auto& group : fixedGroups) {

        if (group->empty())
            continue;

        auto it = group->begin();
        uint32_t first = *it;
        ++it;

        for (; it != group->end(); ++it) {
            dsu.unite(first, *it);
        }
    }

    //
    // Rebuild merged groups
    //
    std::unordered_map<uint32_t, std::unordered_set<uint32_t>> merged;

    for (const auto& group : fixedGroups) {
        for (uint32_t v : *group) {
            merged[dsu.find(v)].insert(v);
        }
    }

    //
    // Replace original vector
    //
    fixedGroups.clear();

    for (auto& [_, group] : merged) {
        fixedGroups.emplace_back(
            std::make_unique<std::unordered_set<uint32_t>>(std::move(group)));
    }
}


//***** Cloned functions to make this work somehow
//

using V3Hyper::OrderMoveVertex;
using V3Sched::LogicByScope;

namespace V3Hyper {

namespace {

struct NbaLogic {
    AstScope* scopep;
    AstSenTree* senTreep;
    std::vector<AstNode*> logicp;
    LogicByScope* lbs;
};

class SchedSenVertex final : public V3GraphVertex {
    VL_RTTI_IMPL(SchedSenVertex, V3GraphVertex)
    const AstSenItem* const m_senItemp;

public:
    SchedSenVertex(V3Graph* graphp, const AstSenItem* senItemp)
        : V3GraphVertex{graphp}
        , m_senItemp{senItemp} {}

    // LCOV_EXCL_START // Debug code
    string name() const override {
        std::ostringstream os;
        V3EmitV::verilogForTree(const_cast<AstSenItem*>(m_senItemp), os);
        return os.str();
    }
    string dotShape() const override { return "doubleoctagon"; }
    string dotColor() const override { return "red"; }
    // LCOV_EXCL_STOP
};

class SchedLogicVertex final : public V3GraphVertex {
    VL_RTTI_IMPL(SchedLogicVertex, V3GraphVertex)
    AstScope* const m_scopep;
    AstSenTree* const m_senTreep;
    AstNode* const m_logicp;

public:
    LogicByScope* const m_lbs;

    SchedLogicVertex(V3Graph* graphp, AstScope* scopep, AstSenTree* senTreep, AstNode* logicp, LogicByScope* lbs)
        : V3GraphVertex{graphp}
        , m_scopep{scopep}
        , m_senTreep{senTreep}
        , m_logicp{logicp}
        , m_lbs{lbs} {}
    AstScope* scopep() const { return m_scopep; }
    AstSenTree* senTreep() const { return m_senTreep; }
    AstNode* logicp() const { return m_logicp; }

    // LCOV_EXCL_START // Debug code
    string name() const override VL_MT_STABLE {
        return m_logicp->typeName() + ("\n" + m_logicp->fileline()->ascii());
    };
    string dotShape() const override { return "rectangle"; }
    // LCOV_EXCL_STOP
};

class SchedVarVertex final : public V3GraphVertex {
    VL_RTTI_IMPL(SchedVarVertex, V3GraphVertex)
    const AstVarScope* const m_vscp;

public:
    SchedVarVertex(V3Graph* graphp, AstVarScope* vscp)
        : V3GraphVertex{graphp}
        , m_vscp{vscp} {}

    AstVar* varp() const { return m_vscp->varp(); }

    // LCOV_EXCL_START // Debug code
    string name() const override VL_MT_STABLE { return m_vscp->name(); }
    string dotShape() const override {
        return m_vscp->scopep()->isTop() && m_vscp->varp()->isNonOutput() ? "invhouse" : "ellipse";
    }
    string dotColor() const override {
        return m_vscp->scopep()->isTop() && m_vscp->varp()->isNonOutput() ? "green" : "black";
    }
    // LCOV_EXCL_STOP
};

class SchedGraphBuilder final : public VNVisitor {
    // NODE STATE
    // AstVarScope::user1() -> SchedVarVertex
    // AstSenItem::user1p() -> SchedSenVertex
    // AstVarScope::user2() -> bool: Read of this AstVarScope triggers this logic.
    //                         Used only for hybrid logic.
    const VNUser1InUse m_user1InUse;
    const VNUser2InUse m_user2InUse;

    // STATE
    V3Graph* const m_graphp = new V3Graph;  // The dataflow graph being built
    // The vertices associated with a unique AstSenItem
    std::unordered_map<VNRef<AstSenItem>, SchedSenVertex*> m_senVertices;
    AstScope* m_scopep = nullptr;  // AstScope of the current AstActive
    AstSenTree* m_senTreep = nullptr;  // AstSenTree of the current AstActive
    LogicByScope* m_lbs = nullptr;
    // Predicate for whether a read of the given variable triggers this block
    std::function<bool(AstVarScope*)> m_readTriggersThisLogic;
    // The DPI export trigger variable, if any
    AstVarScope* const m_dpiExportTriggerp = v3Global.rootp()->dpiExportTriggerp();

    SchedVarVertex* getVarVertex(AstVarScope* vscp) const {
        if (!vscp->user1p()) {
            SchedVarVertex* const vtxp = new SchedVarVertex{m_graphp, vscp};
            // If this variable can be written via a DPI export, add a source edge from the
            // DPI export trigger vertex. This ensures calls to DPI exports that might write a
            // clock end up in the 'act' region.
            if (vscp->varp()->isWrittenByDpi()) {
                new V3GraphEdge{m_graphp, getVarVertex(m_dpiExportTriggerp), vtxp, 1};
            }
            vscp->user1p(vtxp);
        }
        return vscp->user1u().to<SchedVarVertex*>();
    }

    SchedSenVertex* getSenVertex(AstSenItem* senItemp) {
        if (!senItemp->user1p()) {
            // There is a unique SchedSenVertex for each globally unique AstSenItem. Multiple
            // AstSenTree might use the same AstSenItem (e.g.: posedge clk1 or rst, posedge clk2 or
            // rst), so we use a hash map to get the unique SchedSenVertex. (Note: This creates
            // separate vertices for ET_CHANGED and ET_HYBRID over the same expression, but that is
            // OK for now).
            const auto pair = m_senVertices.emplace(*senItemp, nullptr);
            // If it does not exist, create it
            if (pair.second) {
                // Create the vertex
                SchedSenVertex* const vtxp = new SchedSenVertex{m_graphp, senItemp};

                // Connect up the variable references
                if (senItemp->sensp()) {
                    senItemp->sensp()->foreach([&](AstVarRef* refp) {
                        new V3GraphEdge{m_graphp, getVarVertex(refp->varScopep()), vtxp, 1};
                    });
                }

                // Store back to hash map so we can find it next time
                pair.first->second = vtxp;
            }

            // Cache sensitivity vertex
            senItemp->user1p(pair.first->second);
        }
        return senItemp->user1u().to<SchedSenVertex*>();
    }

    void visitLogic(AstNode* nodep) {
        UASSERT_OBJ(m_senTreep, nodep, "Should be under AstActive");

        SchedLogicVertex* const logicVtxp
            = new SchedLogicVertex{m_graphp, m_scopep, m_senTreep, nodep, m_lbs};

        // Clocked or hybrid logic has explicit sensitivity, so add edge from sensitivity vertex
        if (!m_senTreep->hasCombo()) {
            m_senTreep->foreach([this, nodep, logicVtxp](AstSenItem* senItemp) {
                UASSERT_OBJ(senItemp->isClocked() || senItemp->isHybrid(), nodep,
                            "Non-clocked SenItem under clocked SenTree");
                V3GraphVertex* const eventVtxp = getSenVertex(senItemp);
                new V3GraphEdge{m_graphp, eventVtxp, logicVtxp, 10};
            });
        }

        // Add edges based on references
        nodep->foreach([this, logicVtxp](const AstVarRef* vrefp) {
            AstVarScope* const vscp = vrefp->varScopep();
            if (vrefp->access().isReadOrRW() && m_readTriggersThisLogic(vscp)) {
                new V3GraphEdge{m_graphp, getVarVertex(vscp), logicVtxp, 10};
            }
            if (vrefp->access().isWriteOrRW() && !vrefp->varp()->ignoreSchedWrite()) {
                new V3GraphEdge{m_graphp, logicVtxp, getVarVertex(vscp), 10};
            }
        });

        // If the logic calls a 'context' DPI import, it might fire the DPI Export trigger
        if (m_dpiExportTriggerp) {
            nodep->foreach([this, logicVtxp](const AstCCall* callp) {
                if (!callp->funcp()->dpiImportWrapper()) return;
                if (!callp->funcp()->dpiContext()) return;
                new V3GraphEdge{m_graphp, logicVtxp, getVarVertex(m_dpiExportTriggerp), 10};
            });
        }
    }

    // VISIT methods
    void visit(AstActive* nodep) override {
        AstSenTree* const senTreep = nodep->sentreep();
        UASSERT_OBJ(senTreep->hasClocked() || senTreep->hasCombo() || senTreep->hasHybrid(), nodep,
                    "Unhandled");
        UASSERT_OBJ(!m_senTreep, nodep, "Should not nest");

        // Mark explicit sensitivities as not triggering these blocks
        if (senTreep->hasHybrid()) {
            AstNode::user2ClearTree();
            senTreep->foreach([](const AstVarRef* refp) {  //
                refp->varScopep()->user2(true);
            });
        }

        VL_RESTORER(m_senTreep);
        m_senTreep = senTreep;
        iterateChildrenConst(nodep);
    }

    void visit(AstNodeProcedure* nodep) override { visitLogic(nodep); }
    void visit(AstNodeAssign* nodep) override { visitLogic(nodep); }
    void visit(AstCoverToggle* nodep) override { visitLogic(nodep); }

    // Pre and Post logic are handled separately
    void visit(AstAlwaysPre* nodep) override {}
    void visit(AstAlwaysPost* nodep) override {}

    // LCOV_EXCL_START
    // Ignore
    void visit(AstInitialStatic* nodep) override { nodep->v3fatalSrc("Should not need ordering"); }
    void visit(AstInitial* nodep) override {  //
        nodep->v3fatalSrc("Should not need ordering");
    }
    void visit(AstFinal* nodep) override {  //
        nodep->v3fatalSrc("Should not need ordering");
    }

    // Default - Any other AstActive content not handled above will hit this
    void visit(AstNode* nodep) override {  //
        nodep->v3fatalSrc("Should be handled above");
    }
    // LCOV_EXCL_STOP

    SchedGraphBuilder(LogicByScope& clockedLogic, LogicByScope& combinationalLogic,
                      LogicByScope& hybridLogic) {
        // Build the data flow graph
        const auto iter = [this](const LogicByScope& lbs) {
            for (const auto& pair : lbs) {
                m_scopep = pair.first;
                iterate(pair.second);
                m_scopep = nullptr;
            }
        };
        // Clocked logic is never triggered by reads
        m_lbs = &clockedLogic;
        m_readTriggersThisLogic = [](AstVarScope*) { return false; };
        iter(clockedLogic);
        // Combinational logic is always triggered by reads
        m_lbs = &clockedLogic;
        m_readTriggersThisLogic = [](AstVarScope*) { return true; };
        iter(combinationalLogic);
        // Hybrid logic is triggered by all reads, except for reads of the explicit sensitivities
        m_lbs = &clockedLogic;
        m_readTriggersThisLogic = [](AstVarScope* vscp) { return !vscp->user2(); };
        iter(hybridLogic);
    }

public:
    // Build the dataflow graph for partitioning
    static std::unique_ptr<V3Graph> build(LogicByScope& clockedLogic,
                                          LogicByScope& combinationalLogic,
                                          LogicByScope& hybridLogic) {
        SchedGraphBuilder visitor{clockedLogic, combinationalLogic, hybridLogic};
        return std::unique_ptr<V3Graph>{visitor.m_graphp};
    }
};

void colorActiveRegion(V3Graph& graph) {
    // Work queue for depth first traversal
    std::vector<V3GraphVertex*> queue{};

    // Trace from all SchedSenVertex
    for (V3GraphVertex& vtx : graph.vertices()) {
        if (const auto activeEventVtxp = vtx.cast<SchedSenVertex>()) {
            queue.push_back(activeEventVtxp);
        }
    }

    // Depth first traversal
    while (!queue.empty()) {
        // Pop next work item
        V3GraphVertex& vtx = *queue.back();
        queue.pop_back();
        // If not first encounter, move on
        if (vtx.color() != 0) continue;

        // Mark vertex as being in active region
        vtx.color(1);

        // Enqueue all parent vertices that feed this vertex.
        for (V3GraphEdge& edge : vtx.inEdges()) queue.push_back(edge.fromp());

        // Mark top level ports that drive a sensitivity list
        if (SchedVarVertex* const vvtxp = vtx.cast<SchedVarVertex>()) {
            AstVar* const varp = vvtxp->varp();
            if (varp->isPrimaryIO()) varp->setPrimaryClock();
        }

        // If this is a logic vertex, also enqueue all variable vertices that are driven from this
        // logic. This will ensure that if a variable is set in the active region, then all
        // settings of that variable will be in the active region.
        if (vtx.is<SchedLogicVertex>()) {
            for (V3GraphEdge& edge : vtx.outEdges()) {
                UASSERT(edge.top()->is<SchedVarVertex>(), "Should be var vertex");
                queue.push_back(edge.top());
            }
        }
    }
}

//######################################################################
// Order information stored under each AstNode::user1p()...

class OrderUser final {
    // Stored in AstVarScope::user1p, a list of all the various vertices
    // that can exist for one given scoped variable
public:
    // TYPES
    enum class VarVertexType : uint8_t {  // Types of vertices we can create
        STD = 0,
        PRE = 1,
        PORD = 2,
        POST = 3
    };

private:
    // Vertex of each type (if non nullptr)
    std::array<OrderVarVertex*, static_cast<size_t>(VarVertexType::POST) + 1> m_vertexps;

public:
    // METHODS
    OrderVarVertex* getVarVertex(OrderGraph* graphp, AstVarScope* varscp, VarVertexType type) {
        const unsigned idx = static_cast<unsigned>(type);
        OrderVarVertex* vertexp = m_vertexps[idx];
        if (!vertexp) {
            switch (type) {
            case VarVertexType::STD: vertexp = new OrderVarStdVertex{graphp, varscp}; break;
            case VarVertexType::PRE: vertexp = new OrderVarPreVertex{graphp, varscp}; break;
            case VarVertexType::PORD: vertexp = new OrderVarPordVertex{graphp, varscp}; break;
            case VarVertexType::POST: vertexp = new OrderVarPostVertex{graphp, varscp}; break;
            }
            m_vertexps[idx] = vertexp;
        }
        return vertexp;
    }

    // CONSTRUCTORS
    OrderUser() { m_vertexps.fill(nullptr); }
    ~OrderUser() = default;
};

//######################################################################
// OrderBuildVisitor builds the ordering graph of the entire netlist, and
// removes any nodes that are no longer required once the graph is built

class OrderGraphBuilder final : public VNVisitor {
    // TYPES
    enum VarUsage : uint8_t { VU_CON = 0x1, VU_GEN = 0x2 };
    using VarVertexType = OrderUser::VarVertexType;

    // NODE STATE
    //  AstVarScope::user1    -> OrderUser instance for variable (via m_orderUser)
    //  AstVarScope::user2    -> VarUsage within logic blocks
    //  AstVarScope::user3    -> bool: Hybrid sensitivity
    const VNUser1InUse user1InUse;
    const VNUser2InUse user2InUse;
    const VNUser3InUse user3InUse;
    AstUser1Allocator<AstVarScope, OrderUser> m_orderUser;

    // STATE
    OrderGraph* const m_graphp = new OrderGraph;  // The ordering graph built by this visitor
    OrderLogicVertex* m_logicVxp = nullptr;  // Current logic block being analyzed

    // Current AstScope being processed
    AstScope* m_scopep = nullptr;
    // Sensitivity list for clocked logic, nullptr for combinational and hybrid logic
    AstSenTree* m_domainp = nullptr;
    // Sensitivity list for hybrid logic, nullptr for everything else
    AstSenTree* m_hybridp = nullptr;
    // original LogicByScope the current Active was included in
    LogicByScope* m_lbs = nullptr;

    bool m_inClocked = false;  // Underneath clocked AstActive
    bool m_inPre = false;  // Underneath AlwaysPre
    bool m_inPost = false;  // Underneath AstAlwaysPost
    std::function<bool(const AstVarScope*)> m_readTriggersCombLogic;

    // METHODS

    void iterateLogic(AstNode* nodep) {
        UASSERT_OBJ(!m_logicVxp, nodep, "Should not nest");
        // Reset VarUsage
        AstNode::user2ClearTree();
        // Create LogicVertex for this logic node
        m_logicVxp = new OrderLogicVertex{m_graphp, m_scopep, m_domainp, m_hybridp, nodep, m_lbs};
        // Gather variable dependencies based on usage
        iterateChildren(nodep);
        // Finished with this logic
        m_logicVxp = nullptr;
    }

    void iterateActive(const NbaLogic& tuple) {
        UASSERT(m_scopep, "AstActive not under AstScope");
        UASSERT(!m_logicVxp, "AstActive under logic");
        UASSERT(!m_inClocked && !m_domainp && !m_hybridp, "Should not nest");

        VL_RESTORER(m_domainp);
        VL_RESTORER(m_hybridp);
        VL_RESTORER(m_inClocked);

        // This is the original sensitivity of the block (i.e.: not the ref into the trigger vec)

        const AstSenTree* const senTreep = tuple.senTreep;

        m_inClocked = senTreep->hasClocked();

        // Note: We don't need to analyze the sensitivity list, as currently all sensitivity
        // lists simply reference an entry in a trigger vector, which are all set external to
        // the code being ordered.

        // Combinational and hybrid logic will have it's domain assigned based on the driver
        // domains. For clocked logic, we already know its domain.
        if (!senTreep->hasCombo() && !senTreep->hasHybrid()) m_domainp = tuple.senTreep;

        // Hybrid logic also includes additional sensitivities
        if (senTreep->hasHybrid()) {
            m_hybridp = tuple.senTreep;
            // Mark AstVarScopes that are explicit sensitivities
            AstNode::user3ClearTree();
            senTreep->foreach([](const AstVarRef* refp) {  //
                refp->varScopep()->user3(true);
            });
            m_readTriggersCombLogic = [](const AstVarScope* vscp) { return !vscp->user3(); };
        } else {
            // Always triggers
            m_readTriggersCombLogic = [](const AstVarScope*) { return true; };
        }

        // Analyze logic underneath
        for (auto* it : tuple.logicp) {
            iterate(it);
        }
    }

    OrderVarVertex* getVarVertex(AstVarScope* varscp, VarVertexType type) {
        return m_orderUser(varscp).getVarVertex(m_graphp, varscp, type);
    }

    // VISITORS
    void visit(AstActive* nodep) override {
        nodep->v3fatalSrc("AstActive should have all been filtered out");
    }
    void visit(AstNodeVarRef* nodep) override {
        // As we explicitly not visit (see ignored nodes below) any subtree that is not relevant
        // for ordering, we should be able to assert this:
        UASSERT_OBJ(m_scopep, nodep, "AstVarRef not under scope");
        UASSERT_OBJ(m_logicVxp, nodep, "AstVarRef not under logic");
        AstVarScope* const varscp = nodep->varScopep();
        UASSERT_OBJ(varscp, nodep, "Var didn't get varscoped in V3Scope.cpp");

        // Variable reference in logic. Add data dependency.

        // Check whether this variable was already generated/consumed in the same logic. We
        // don't want to add extra edges if the logic has many usages of the same variable,
        // so only proceed on first encounter.
        const bool prevGen = varscp->user2() & VU_GEN;
        const bool prevCon = varscp->user2() & VU_CON;

        // Compute whether the variable is produced (written) here
        const bool gen
            = !prevGen && nodep->access().isWriteOrRW() && !varscp->varp()->ignoreSchedWrite();

        // Compute whether the value is consumed (read) here
        bool con = false;
        if (!prevCon && nodep->access().isReadOrRW()) {
            con = true;
            if (prevGen && !m_inClocked) {
                // Dangerous assumption:
                // If a variable is consumed in the same combinational process that produced it
                // earlier, consider it something like:
                //      foo = 1
                //      foo = foo + 1
                // and still optimize. Note this will break though:
                //      if (sometimes) foo = 1
                //      foo = foo + 1
                // TODO: Do this properly with liveness analysis (i.e.: if live, it's consumed)
                //       Note however that this construct is not nicely synthesizable (yields
                //       latch?).
                con = false;
            }
        }

        // Note: See V3OrderGraph.h about the roles of the various vertex types

        // Variable is produced
        if (gen) {
            // Update VarUsage
            varscp->user2(varscp->user2() | VU_GEN);
            // Add edges for produced variables
            if (m_inPost) {
                if (!varscp->varp()->ignorePostWrite()) {
                    // Add edge from producing LogicVertex -> produced VarStdVertex
                    OrderVarVertex* const varVxp = getVarVertex(varscp, VarVertexType::STD);
                    m_graphp->addHardEdge(m_logicVxp, varVxp, WEIGHT_NORMAL);
                }
                OrderVarVertex* const postVxp = getVarVertex(varscp, VarVertexType::POST);
                // Add edge from produced VarPostVertex -> to producing LogicVertex
                m_graphp->addHardEdge(postVxp, m_logicVxp, WEIGHT_POST);
            } else if (!m_inClocked) {  // Combinational logic
                // Add edge from producing LogicVertex -> produced VarStdVertex
                OrderVarVertex* const varVxp = getVarVertex(varscp, VarVertexType::STD);
                m_graphp->addHardEdge(m_logicVxp, varVxp, WEIGHT_NORMAL);
                // Add edge from produced VarPostVertex -> to producing LogicVertex
                OrderVarVertex* const postVxp = getVarVertex(varscp, VarVertexType::POST);
                m_graphp->addHardEdge(postVxp, m_logicVxp, WEIGHT_POST);
            } else if (m_inPre) {  // AstAlwaysPre
                // Add edge from producing LogicVertex -> produced VarPordVertex
                OrderVarVertex* const ordVxp = getVarVertex(varscp, VarVertexType::PORD);
                m_graphp->addHardEdge(m_logicVxp, ordVxp, WEIGHT_NORMAL);
                // Add edge from producing LogicVertex -> produced VarStdVertex
                OrderVarVertex* const varVxp = getVarVertex(varscp, VarVertexType::STD);
                m_graphp->addHardEdge(m_logicVxp, varVxp, WEIGHT_NORMAL);
            } else {
                // Sequential (clocked) logic
                // Add edge from produced VarPordVertex -> to producing LogicVertex
                OrderVarVertex* const ordVxp = getVarVertex(varscp, VarVertexType::PORD);
                m_graphp->addHardEdge(ordVxp, m_logicVxp, WEIGHT_NORMAL);
                // Add edge from producing LogicVertex-> to produced VarStdVertex
                OrderVarVertex* const varVxp = getVarVertex(varscp, VarVertexType::STD);
                m_graphp->addHardEdge(m_logicVxp, varVxp, WEIGHT_NORMAL);
            }
        }

        // Variable is consumed
        if (con) {
            // Update VarUsage
            varscp->user2(varscp->user2() | VU_CON);
            // Add edges
            if (m_inPost) {
                // Combinational logic
                if (!varscp->varp()->ignorePostRead() && m_readTriggersCombLogic(varscp)) {
                    // Ignore explicit sensitivities
                    OrderVarVertex* const varVxp = getVarVertex(varscp, VarVertexType::STD);
                    // Add edge from consumed VarStdVertex -> to consuming LogicVertex
                    m_graphp->addHardEdge(varVxp, m_logicVxp, WEIGHT_MEDIUM);
                }
            } else if (!m_inClocked) {  // Combinational logic
                if (m_readTriggersCombLogic(varscp)) {
                    // Ignore explicit sensitivities
                    OrderVarVertex* const varVxp = getVarVertex(varscp, VarVertexType::STD);
                    // Add edge from consumed VarStdVertex -> to consuming LogicVertex
                    m_graphp->addHardEdge(varVxp, m_logicVxp, WEIGHT_MEDIUM);
                }
            } else if (m_inPre) {
                // AstAlwaysPre logic
                // Add edge from consumed VarPreVertex -> to consuming LogicVertex
                // This one is cutable (vs the producer) as there's only one such consumer,
                // but may be many producers
                OrderVarVertex* const preVxp = getVarVertex(varscp, VarVertexType::PRE);
                m_graphp->addSoftEdge(preVxp, m_logicVxp, WEIGHT_PRE);
            } else {
                // Sequential (clocked) logic
                // Add edge from consuming LogicVertex -> to consumed VarPreVertex
                // Generation of 'pre' because we want to indicate it should be before
                // AstAlwaysPre
                OrderVarVertex* const preVxp = getVarVertex(varscp, VarVertexType::PRE);
                m_graphp->addHardEdge(m_logicVxp, preVxp, WEIGHT_NORMAL);
                // Add edge from consuming LogicVertex -> to consumed VarPostVertex
                OrderVarVertex* const postVxp = getVarVertex(varscp, VarVertexType::POST);
                m_graphp->addHardEdge(m_logicVxp, postVxp, WEIGHT_POST);
            }
        }
    }
    void visit(AstCCall* nodep) override { iterateChildren(nodep); }

    //--- Logic akin to SystemVerilog Processes (AstNodeProcedure)
    void visit(AstInitial* nodep) override {  // LCOV_EXCL_START
        nodep->v3fatalSrc("AstInitial should not need ordering");
    }  // LCOV_EXCL_STOP
    void visit(AstInitialStatic* nodep) override {  // LCOV_EXCL_START
        nodep->v3fatalSrc("AstInitialStatic should not need ordering");
    }  // LCOV_EXCL_STOP
    void visit(AstInitialAutomatic* nodep) override {  //
        iterateLogic(nodep);
    }
    void visit(AstAlways* nodep) override {  //
        iterateLogic(nodep);
    }
    void visit(AstAlwaysPre* nodep) override {
        UASSERT_OBJ(!m_inPre, nodep, "Should not nest");
        VL_RESTORER(m_inPre);
        m_inPre = true;
        iterateLogic(nodep);
    }
    void visit(AstAlwaysPost* nodep) override {
        UASSERT_OBJ(!m_inPost, nodep, "Should not nest");
        VL_RESTORER(m_inPost);
        m_inPost = true;
        iterateLogic(nodep);
    }
    void visit(AstAlwaysObserved* nodep) override {  //
        nodep->v3fatalSrc("AstAlwaysObserverd should not appear in repcut");
    }
    void visit(AstAlwaysReactive* nodep) override {  //
        nodep->v3fatalSrc("AstAlwaysReactive should not appear in repcut");
    }
    void visit(AstFinal* nodep) override {  // LCOV_EXCL_START
        nodep->v3fatalSrc("AstFinal should not need ordering");
    }  // LCOV_EXCL_STOP

    //--- Verilator concoctions
    void visit(AstCoverToggle* nodep) override {  //
        iterateLogic(nodep);
    }

    //--- Ignored nodes
    void visit(AstVar*) override {}
    void visit(AstVarScope* nodep) override { nodep->v3fatalSrc("Should not reach V3Order"); }
    void visit(AstCell* nodep) override { nodep->v3fatalSrc("Should not reach V3Order"); }
    void visit(AstTypeTable* nodep) override { nodep->v3fatalSrc("Should not reach V3Order"); }
    void visit(AstConstPool* nodep) override { nodep->v3fatalSrc("Should not reach V3Order"); }
    void visit(AstClass* nodep) override { nodep->v3fatalSrc("Should not reach V3Order"); }
    void visit(AstCFunc*) override {
        // Calls to DPI exports handled with AstCCall. /* verilator public */ functions are
        // ignored for now (and hence potentially mis-ordered), but could use the same or
        // similar mechanism as DPI exports. Every other impure function (including those
        // that may set a non-local variable) must have been inlined in V3Task.
    }

    //---
    void visit(AstNode* nodep) override { iterateChildren(nodep); }

    // CONSTRUCTOR
    OrderGraphBuilder(const std::vector<NbaLogic>& coll) {
        // Build the graph
        for (const auto& tuple : coll) {
            m_scopep = tuple.scopep;
            m_lbs = tuple.lbs;
            iterateActive(tuple);
            m_scopep = nullptr;
            m_lbs = nullptr;
        }
    }
    ~OrderGraphBuilder() override = default;

public:
    // Process the netlist and return the constructed ordering graph. It's 'process' because
    // this visitor does change the tree (removes some nodes related to DPI export trigger).
    static std::unique_ptr<OrderGraph> apply(std::vector<NbaLogic>& coll) {
        return std::unique_ptr<OrderGraph>{OrderGraphBuilder{coll}.m_graphp};
    }
};

void orderOrderGraph(OrderGraph& graph, const std::string& tag) {
    // Dump data
    if (dumpGraphLevel()) graph.dumpDotFilePrefixed(tag + "_orderg_pre");

    // Break cycles. Note that the OrderGraph only contains cuttable cycles
    // (soft constraints). Actual logic loops must have been eliminated by
    // the introduction of Hybid sensitivity expressions, before invoking
    // ordering (e.g. in V3SchedAcyclic).
    graph.acyclic(&V3GraphEdge::followAlwaysTrue);
    if (dumpGraphLevel()) graph.dumpDotFilePrefixed(tag + "_orderg_acyc");

    // Assign ranks so we know what to follow, then sort vertices and edges by that ordering
    graph.order();
    if (dumpGraphLevel()) graph.dumpDotFilePrefixed(tag + "_orderg_order");
}

//######################################################################
// ProcessDomains class

class V3OrderProcessDomains final {
    // NODE STATE
    //  AstNode::user4  -> Used by V3Const::constifyExpensiveEdit

    // STATE
    OrderGraph& m_graph;  // The ordering graph

    // This is a function provided by the invoker of the ordering that can provide additional
    // sensitivity expression that when triggered indicates the passed AstVarScope might have
    // changed external to the code being ordered.
    // const V3Order::ExternalDomainsProvider m_externalDomains;

    SenTreeFinder m_finder;  // Global AstSenTree manager

    // Sentinel value indicating a vertex can be deleted. Never dereferenced, so any non-nullptr
    // value will do. Use something that wil crash quickly if used.
    AstSenTree* const m_deleteDomainp = reinterpret_cast<AstSenTree*>(1);
    // Logic that is never triggered and hence can be deleted
    std::vector<OrderLogicVertex*> m_logicpsToDelete;

    // METHODS

    // Dump a domain for debugging
    std::string debugDomain(AstSenTree* domainp) {
        return cvtToHex(domainp)
               + (domainp == m_deleteDomainp ? " [DEL]"
                  : domainp->hasCombo()      ? " [COMB]"
                  : domainp->isMulti()       ? " [MULT]"
                                             : "");
    }

    // Make a domain that merges the two domains, but don't yet simplify or add to global list
    AstSenTree* combineDomains(AstSenTree* ap, AstSenTree* bp) {
        if (ap == bp) return ap;
        if (ap == m_deleteDomainp) return bp;
        UASSERT_OBJ(bp != m_deleteDomainp, bp, "'bp' Should not be delete domain");
        // If either tree has a backp, it is an existing tree, otherwise it is an intermediae
        // created in this function.
        // Clone existing 'ap' tree, or reuse intermediate
        AstSenTree* const senTreep = ap->backp() ? ap->cloneTree(false) : ap;
        // Clone or move items from 'bp'
        if (bp->backp()) {
            senTreep->addSensesp(bp->sensesp()->cloneTree(true));
        } else {
            senTreep->addSensesp(bp->sensesp()->unlinkFrBackWithNext());
            VL_DO_DANGLING(bp->deleteTree(), bp);
        }
        return senTreep;
    }

    AstSenTree* simplifyDomain(AstSenTree* senTreep) {
        // If it has a back pointer, then it is already one of the existing global trees
        if (senTreep->backp()) return senTreep;
        V3Const::constifyExpensiveEdit(senTreep);  // Remove duplicates
        senTreep->multi(true);  // Comment that it was made from 2 domains
        AstSenTree* const resultp = m_finder.getSenTree(senTreep);
        VL_DO_DANGLING(senTreep->deleteTree(), senTreep);  // getSenTree clones, so delete this
        return resultp;
    }

    // The graph routines have already sorted the vertexes and edges into best->worst order
    // Assign clock domains to each signal.
    //     Sequential logic already hae their domain defined.
    //     Combo logic may be pushed into a seq domain if all its inputs are the same domain,
    //     else, if all inputs are from flops, it's end-of-sequential code
    //     else, it's full combo code
    void processDomains() {
        UINFO(2, "  Domains...");
        // Buffer to hold external sensitivities
        std::vector<AstSenTree*> externalDomainps;
        // For each vertex
        for (V3GraphVertex& it : m_graph.vertices()) {
            OrderEitherVertex* const vtxp = it.as<OrderEitherVertex>();
            UINFO(5, "    pdi: " << vtxp);
            // Sequential logic already has its domain set
            if (vtxp->domainp()) continue;

            AstSenTree* domainp = nullptr;
            // For logic, start with the explicit hybrid sensitivities
            OrderLogicVertex* const lvtxp = vtxp->cast<OrderLogicVertex>();
            if (lvtxp) domainp = lvtxp->hybridp();
            if (domainp) {
                UINFO(6, "      hybr d=" << debugDomain(domainp) << " " << vtxp);
                UASSERT(domainp->backp(), "Hybrid senTree should have backp");
            }

            // For each incoming edge, examine the source vertex
            for (V3GraphEdge& edge : vtxp->inEdges()) {
                OrderEitherVertex* const fromVtxp = edge.fromp()->as<OrderEitherVertex>();
                // Cut edge
                if (!edge.weight()) continue;
                //
                if (!fromVtxp->domainMatters()) continue;

                AstSenTree* fromDomainp = fromVtxp->domainp();

                UINFO(6, "      from d=" << debugDomain(fromDomainp) << " " << fromVtxp);
                UASSERT(fromDomainp == m_deleteDomainp || !fromDomainp->hasCombo(),
                        "There should be no need for combinational domains");
                UASSERT(fromDomainp == m_deleteDomainp || fromDomainp->backp(),
                        "Driver SenTree should have backp");

                // // Add in any external domains of variables
                // if (OrderVarVertex* const varVtxp = fromVtxp->cast<OrderVarVertex>()) {
                //     AstVarScope* const vscp = varVtxp->vscp();
                //     externalDomainps.clear();
                //     // m_externalDomains(vscp, externalDomainps);
                //     for (AstSenTree* const externalDomainp : externalDomainps) {
                //         UINFO(6, "      xtrn d=" << debugDomain(externalDomainp) << " " << fromVtxp
                //                                  << " because of " << vscp);
                //         UASSERT_OBJ(!externalDomainp->hasCombo(), vscp,
                //                     "There should be no need for combinational domains");
                //         UASSERT_OBJ(externalDomainp->backp(), vscp,
                //                     "External SenTree should have backp()");
                //         fromDomainp = combineDomains(fromDomainp, externalDomainp);
                //     }
                // }

                // Irrelevant input vertex (never triggered internally)
                if (fromDomainp == m_deleteDomainp) continue;

                if (!domainp) {
                    // First input to this vertex that we are processing
                    domainp = fromDomainp;
                } else {
                    // Make a domain that merges the two domains
                    domainp = combineDomains(domainp, fromDomainp);
                }
            }

            // If nothing triggers this vertex, we can delete the corresponding logic
            if (!domainp) {
                domainp = m_deleteDomainp;
                if (lvtxp) m_logicpsToDelete.push_back(lvtxp);
            } else {
                // Simplify and create canonical global SenTree
                domainp = simplifyDomain(domainp);
            }

            // Set the domain of the vertex
            vtxp->domainp(domainp);

            UINFO(5, "      done d=" << debugDomain(domainp) << " " << vtxp);
        }
    }

    void processEdgeReport() {
        // Make report of all signal names and what clock edges they have
        const string filename = v3Global.debugFilename("_order_edges.txt");
        const std::unique_ptr<std::ofstream> logp{V3File::new_ofstream(filename)};
        if (logp->fail()) v3fatal("Can't write file: " << filename);

        std::deque<string> report;

        for (V3GraphVertex& vtx : m_graph.vertices()) {
            if (OrderVarVertex* const vvertexp = vtx.cast<OrderVarVertex>()) {
                string name(vvertexp->vscp()->prettyName());
                if (vtx.is<OrderVarPreVertex>()) {
                    name += " {PRE}";
                } else if (vtx.is<OrderVarPostVertex>()) {
                    name += " {POST}";
                } else if (vtx.is<OrderVarPordVertex>()) {
                    name += " {PORD}";
                }
                std::ostringstream os;
                os.setf(std::ios::left);
                os << "  " << cvtToHex(vvertexp->vscp()) << " " << std::setw(50) << name << " ";
                AstSenTree* const senTreep = vvertexp->domainp();
                if (senTreep == m_deleteDomainp) {
                    os << "DELETED";
                } else {
                    for (AstSenItem* senItemp = senTreep->sensesp(); senItemp;
                         senItemp = VN_AS(senItemp->nextp(), SenItem)) {
                        if (senItemp != senTreep->sensesp()) os << " or ";
                        V3EmitV::verilogForTree(senItemp, os);
                    }
                }
                report.push_back(os.str());
            }
        }

        *logp << "Signals and their clock domains:\n";
        stable_sort(report.begin(), report.end());
        for (const string& i : report) *logp << i << '\n';
    }

    // CONSTRUCTOR
    V3OrderProcessDomains(AstNetlist* netlistp, OrderGraph& graph)
        : m_graph{graph}
        , m_finder{netlistp} {

        // Assign vertices to their sensitivity domains
        processDomains();
        if (dumpGraphLevel()) m_graph.dumpDotFilePrefixed("_orderg_domain");

        // Report domain assignments if requested
        // if (dumpLevel()) processEdgeReport();

        // Delete logic that is never triggered
        for (OrderLogicVertex* const lVtxp : m_logicpsToDelete) {
            UASSERT_OBJ(lVtxp->domainp() == m_deleteDomainp, lVtxp,
                        "Should have been marked as deleted");
            // don't mutate original AST!!
            // lVtxp->nodep()->unlinkFrBack()->deleteTree();
            lVtxp->unlinkDelete(&m_graph);
        }
    }

    ~V3OrderProcessDomains() = default;

public:
    // Order the logic
    static void apply(AstNetlist* netlistp, OrderGraph& graph) {
        V3OrderProcessDomains{netlistp, graph};
    }
};

void processDomains(AstNetlist* netlistp,  //
                    OrderGraph& graph) {
    V3OrderProcessDomains::apply(netlistp, graph);
}

}  // namespace

//***** See below for main transformation engine

//######################################################################

void addLogic(std::vector<NbaLogic>& container, AstScope* scopep, AstSenTree* senTreep, AstNode* logicp, LogicByScope* origLbs) {
    if (container.empty() || container.back().scopep != scopep || container.back().senTreep != senTreep) {
        container.emplace_back((NbaLogic){
            .scopep = scopep,
            .senTreep = senTreep,
            .logicp = (std::vector<AstNode*>){logicp},
            .lbs = origLbs,
        });
    } else {
        container.back().logicp.emplace_back(logicp);
    }
}

class HyperMergeInfo {
    int m_partitionId;
    bool m_isClone;

public:
    HyperMergeInfo(int partitionId, bool isClone = false)
        : m_partitionId{partitionId},
          m_isClone{isClone} {}
    int partitionId() const { return m_partitionId; }
    bool isClone() const { return m_isClone; }
};


#include "V3OrderHypergraphRename.h"

//######################################################################
// Hypergraph class functions

void V3OrderHyperGraph::repcut(AstNetlist* netlistp, V3Sched::LogicClasses& logicClasses) {
    UINFO(2, __FUNCTION__ << ":");
    UINFO(2, "Hello from V3OrderHyperGraph.cpp");

    // Figure out which logic runs in the nba region
    std::vector<NbaLogic> nba_partition;
    {

        const std::unique_ptr<V3Graph> graphp
            = SchedGraphBuilder::build(logicClasses.m_clocked, logicClasses.m_comb, logicClasses.m_hybrid);
        if (dumpGraphLevel() >= 6) graphp->dumpDotFilePrefixed("repcut-sched");

        // Partition into Active and NBA regions
        colorActiveRegion(*(graphp.get()));
        if (dumpGraphLevel() >= 6) graphp->dumpDotFilePrefixed("sched-partitioned", true);

        std::vector<NbaLogic> act_partition;

        for (V3GraphVertex& vtx : graphp->vertices()) {
            if (const auto lvtxp = vtx.cast<SchedLogicVertex>()) {
                if (lvtxp->color() == 0) {
                    addLogic(nba_partition, lvtxp->scopep(), lvtxp->senTreep(), lvtxp->logicp(), lvtxp->m_lbs);
                } else {
                    addLogic(act_partition, lvtxp->scopep(), lvtxp->senTreep(), lvtxp->logicp(), lvtxp->m_lbs);
                }
            }
        }

        // Partition the Pre logic
        {
            const VNUser1InUse user1InUse;  // AstVarScope::user1() -> bool: read in Active region
            const VNUser2InUse user2InUse;  // AstVarScope::user2() -> bool: written in Active region

            const auto markVars = [](AstNode* nodep) {
                nodep->foreach([](const AstNodeVarRef* vrefp) {
                    AstVarScope* const vscp = vrefp->varScopep();
                    if (vrefp->access().isReadOrRW()) vscp->user1(true);
                    if (vrefp->access().isWriteOrRW() && !vrefp->varp()->ignoreSchedWrite())
                        vscp->user2(true);
                });
            };

            for (const auto& tuple : act_partition) {
                markVars(tuple.senTreep);
                for (const auto node : tuple.logicp) {
                    markVars(node);
                }
            }

            // AstAlwaysPre and AstAlwaysPost should only appear under a clocked
            // AstActive, and should be the only thing left at this point.
            // BUT WE DON'T MUTATE SO TO BE EXPECTED STILL
            for (const auto& pair : logicClasses.m_clocked) {
                AstScope* const scopep = pair.first;
                AstActive* const activep = pair.second;
                for (AstNode *nodep = activep->stmtsp(), *nextp; nodep; nodep = nextp) {
                    nextp = nodep->nextp();
                    if (AstAlwaysPre* const logicp = VN_CAST(nodep, AlwaysPre)) {
                        bool toActiveRegion = false;
                        logicp->foreach([&](const AstNodeVarRef* vrefp) {
                            AstVarScope* const vscp = vrefp->varScopep();
                            if (vrefp->access().isReadOnly()) {
                                // Variable only read in Pre, and is written in active region
                                if (vscp->user2()) toActiveRegion = true;
                            } else {
                                // Variable written in Pre, and referenced in active region
                                if (vscp->user1() || vscp->user2()) toActiveRegion = true;
                            }
                        });
                        if (!toActiveRegion) {
                            addLogic(nba_partition, scopep, activep->sentreep(), logicp, &logicClasses.m_clocked);
                        }
                    } else if (AstAlwaysPost* const logicp = VN_CAST(nodep, AlwaysPost)) {
                        addLogic(nba_partition, scopep, activep->sentreep(), logicp, &logicClasses.m_clocked);
                    }
                }
            }
        }
    }

    std::unique_ptr<OrderGraph> orderGraph;
    std::unique_ptr<V3Hyper::OrderMoveGraph> moveGraph;
    {
        // create ordering graph in nba region
        orderGraph = OrderGraphBuilder::apply(nba_partition);
        orderOrderGraph(*orderGraph, "repcut-nba");

        // Assign sensitivity domains to combinational logic
        processDomains(netlistp, *orderGraph);

        V3Hyper::OrderMoveDomScope::clear();
        moveGraph = V3Hyper::OrderMoveGraph::build(*orderGraph);
        if (dumpGraphLevel() >= 9) moveGraph->dumpDotFilePrefixed("repcut_ordermv");
    }



    {
        // Step 1: bypass all var vertices
        std::vector<OrderMoveVertex*> varVerts;
        for (V3GraphVertex& vtx : moveGraph->vertices()) {
            OrderMoveVertex& mvtx = static_cast<OrderMoveVertex&>(vtx);
            if (!mvtx.logicp()) {
                varVerts.push_back(&mvtx);
            }
        }
        for (OrderMoveVertex* vvp : varVerts) {
            vvp->rerouteEdges(moveGraph.get());
            vvp->unlinkDelete(moveGraph.get());
        }
        // Step 2: remove duplicate Logic→Logic edges created above
        moveGraph->removeRedundantEdgesMax(&V3GraphEdge::followAlwaysTrue);
        if (dumpGraphLevel()) moveGraph->dumpDotFilePrefixed("_repcut_logic2logic");
    }



    ///// START OF HYPERGRAPH ALGORITHM ///////
    uint64_t originalInstrCount = 0;

    std::unordered_set<const AstVarScope*> nbaReadWrites;
    {
        std::unordered_set<const AstVarScope*> nbaReads;
        GraphStreamUnordered sinkOrder{moveGraph.get(), GraphWay::FORWARD};
        while (const V3GraphVertex* const vtxp = sinkOrder.nextp()) {
            auto* mvtxp = static_cast<const OrderMoveVertex*>(vtxp);
            OrderLogicVertex* const logicp = mvtxp->logicp();
            if (AstNode* const rootp = logicp->nodep()) {
                rootp->foreach([&nbaReads, &nbaReadWrites](AstNodeVarRef* nodep) {
                    AstVar* varp = nodep->varp();
                    if (varp) {
                        VAccess const access = nodep->access();
                        if (access.isReadOnly()) {
                            nbaReads.emplace(nodep->varScopep());
                        } else if (access.isWriteOnly() && nbaReads.find(nodep->varScopep()) != nbaReads.end()) {
                            nbaReadWrites.emplace(nodep->varScopep());
                        } else if (access.isRW()) {
                            nbaReads.emplace(nodep->varScopep());
                            nbaReadWrites.emplace(nodep->varScopep());
                        }
                    }
                });
            }
        }
        UINFO(2, "Found " << nbaReadWrites.size() << " writes after reads");
        // for (const auto* it : nbaReadWrites) {
        //     UINFO(2, it->name() << " is written after being read");
        // }
    }

    // std::unordered_set<const AstVar*> nba_reads;
    // std::unordered_set<const AstVar*> nba_writes;
    // std::unordered_set<const AstVar*> nonNbaReads;
    // std::unordered_set<const AstVar*> nonNbaWrites;
    //
    // for (V3GraphVertex& vtx : moveGraph->vertices()) {
    //     OrderMoveVertex& mvtx = static_cast<OrderMoveVertex&>(vtx);
    //     if (OrderLogicVertex* const logicp = mvtx.logicp()) {
    //         if (AstNode* const rootp = logicp->nodep()) {
    //             rootp->foreach([&](AstNode* nodep) {
    //                 if (AstNodeVarRef* const varref = VN_CAST(nodep, NodeVarRef)) {
    //                     VAccess const access = varref->access();
    //                     if (access.isRW()) {
    //                        UINFO(2, "RW access found!");
    //                     } else if (access.isReadOnly()) {
    //                        nba_reads.emplace(varref->varp());
    //                     } else if (access.isWriteOnly()) {
    //                        nba_writes.emplace(varref->varp());
    //                     }
    //                 }
    //                 // if (!nodep->isPure()) {
    //                 //     UINFO(2, "Impure node found!!" << nodep->type());
    //                 // }
    //             });
    //         }
    //     }
    // }
    // v3Global.rootp()->foreach([&](AstNode* nodep) {
    //     if (AstNodeVarRef* const varref = VN_CAST(nodep, NodeVarRef)) {
    //         VAccess const access = varref->access();
    //         if (access.isRW()) {
    //             UINFO(2, "RW access found!");
    //         }
    //         if (access.isReadOrRW() && nba_writes.find(varref->varp()) != nba_writes.end()) {
    //             nonNbaReads.emplace(varref->varp());
    //         }
    //         if (access.isWriteOrRW() && nba_reads.find(varref->varp()) != nba_reads.end()) {
    //             nonNbaWrites.emplace(varref->varp());
    //         }
    //     }
    // });
    //
    // UINFO(2, "NBA reads: " << nba_reads.size());
    // UINFO(2, "NBA writes: " << nba_writes.size());
    // UINFO(2, "Non-NBA reads: " << nonNbaReads.size());
    // UINFO(2, "Non-NBA writes: " << nonNbaWrites.size());
    //
    // std::unordered_set<const AstVar*> nba_vars = nba_reads;
    // nba_vars.insert(nba_writes.begin(), nba_writes.end());
    //
    // int fullyCloneableCount = 0;
    //
    // for (const auto& nbaVar : nba_vars) {
    //     if (nonNbaReads.find(nbaVar) == nonNbaReads.end() && nonNbaWrites.find(nbaVar) == nonNbaWrites.end()) {
    //         fullyCloneableCount++;
    //         // UINFO(2, "Fully cloneable: " << nbaVar->name());
    //     }
    // }
    //
    // std::unordered_set<const AstVar*> root_vars;
    // v3Global.rootp()->foreach([&](AstNode* nodep) {
    //     if (AstVar* const nbaVar = VN_CAST(nodep, Var)) {
    //         if (nba_vars.find(nbaVar) != nba_vars.end()) {
    //             root_vars.emplace(nbaVar);
    //         }
    //     }
    // });
    // UINFO(2, "Missing NBA vars in root: " << (nba_vars.size() - root_vars.size()));
    // UINFO(2, "Fully cloneable: " << fullyCloneableCount);




    // Create clusters for Hypergraph!!

    std::vector<OrderMoveVertex*> sinks;
    for (V3GraphVertex& vtx : moveGraph->vertices()) {
        OrderMoveVertex& mvtx = static_cast<OrderMoveVertex&>(vtx);
        originalInstrCount += V3InstrCount::count(mvtx.logicp()->nodep(), false);
        if (mvtx.outEmpty()) {
            sinks.emplace_back(&mvtx);
        }
    }
    UINFO(2, "Making cones based on " << sinks.size() << " sink vertices");
    UINFO(2, "Original instruction count " << originalInstrCount);

    // Clear user pointer for cluster mapping
    moveGraph->userClearVertices();
    moveGraph->userClearEdges();


    // Keep track of which groups of sink ids exist in the graph
    std::vector<std::unique_ptr<std::unordered_set<uint32_t>>> clusterMappings;
    std::unordered_map<std::unordered_set<uint32_t>*, uint64_t> weightMappings;
    // std::unordered_map<std::unordered_set<uint32_t>*, uint64_t> extraWeightMappings;
    std::unordered_set<std::unordered_set<uint32_t>*> impureClusters;
    uint32_t edge_vertex_counts = 0;
    uint32_t coneCount = 0;
    for (OrderMoveVertex* seed : sinks) {
        // initialize the sinks with their unique id (0..n)
        clusterMappings.emplace_back(std::make_unique<std::unordered_set<uint32_t>>(std::unordered_set<uint32_t>{coneCount++}));
        seed->userp(clusterMappings.back().get());
    }
    UINFO(2, "Set up " << coneCount << " sink nodes");
    {
        GraphStreamUnordered sinkOrder{moveGraph.get(), GraphWay::REVERSE};
        while (const V3GraphVertex* const vtxp = sinkOrder.nextp()) {
            auto* mvtxp = static_cast<const OrderMoveVertex*>(vtxp);
            OrderLogicVertex* const logicp = mvtxp->logicp();
            // get sink ids from the current vertex (assumed not-null due to algorithm)
            std::unordered_set<uint32_t>* childCluster = static_cast<std::unordered_set<uint32_t>*>(mvtxp->userp());
            for (const V3GraphEdge& vtxEdge : mvtxp->inEdges()) {
                // get all parents that feed into the current vertex
                auto* parentVtx = static_cast<OrderMoveVertex*>(vtxEdge.fromp());
                if (const std::unordered_set<uint32_t>* clusterp = static_cast<std::unordered_set<uint32_t>*>(parentVtx->userp())) {
                    // merge child and parent when parent already has other sink ids
                    bool isContained = true;
                    // check if the current vertex's sink ids are already present in the parent's sink ids
                    for (uint32_t value : *childCluster) {
                        if (clusterp->count(value) == 0) {
                            isContained = false;
                            break;
                        }
                    }
                    if (!isContained) {
                        // try to find cluster of sink ids that already have both
                        // current vertex and parent sink ids in it
                        bool foundCluster = false;
                        for (auto& cluster : clusterMappings) {
                            isContained = true;
                            // check if current vertex's sink ids are in the current cluster
                            for (const auto& value : *childCluster) {
                                if (!cluster->count(value)) {
                                    isContained = false;
                                    break;
                                }
                            }
                            // check if the parent's sink ids are in the current cluster
                            for (const auto& value : *clusterp) {
                                if (!cluster->count(value)) {
                                    isContained = false;
                                    break;
                                }
                            }
                            // if all sink ids from current vertex and parent are
                            // here, check for exact cover of this cluster by
                            // comparing other way round
                            if (isContained) {
                                for (const auto& value : *cluster) {
                                    if (!clusterp->count(value) && !childCluster->count(value)) {
                                        isContained = false;
                                        break;
                                    }
                                }
                            }
                            foundCluster = isContained;
                            if (isContained) {
                                // this cluster is exact cover of child and parent,
                                // so grow parent cluster to this child
                                parentVtx->userp(cluster.get());
                                break;
                            }
                        }
                        if (!foundCluster) {
                            // no cluster already covers both child and parent,
                            // this means we need to create a new cluster with
                            // both current vertex's sink ids and parent sink ids
                            // included in it
                            clusterMappings.emplace_back(std::make_unique<std::unordered_set<uint32_t>>(*clusterp));
                            clusterMappings.back()->insert(childCluster->begin(), childCluster->end());
                            edge_vertex_counts += clusterMappings.back()->size();
                            parentVtx->userp(clusterMappings.back().get());
                        }
                    }
                } else {
                    // if parent is not initialized yet, simply copy current vertex's sink ids
                    parentVtx->userp(childCluster);
                }
            }
        }
        UINFO(2, "Computed " << coneCount << " cones with " << clusterMappings.size() << " clusters");
    }

    // assign weights to the graph
    {
        uint32_t impureCount = 0;
        for (V3GraphVertex& vtx : moveGraph->vertices()) {
            OrderMoveVertex& mvtx = static_cast<OrderMoveVertex&>(vtx);
            OrderLogicVertex* const logicp = mvtx.logicp();
            std::unordered_set<uint32_t>* childCluster = static_cast<std::unordered_set<uint32_t>*>(mvtx.userp());
            if (!deepPurityCheck(logicp->nodep(), false)) {
                impureCount += 1;
                // impureClusters.emplace(childCluster);
            }
            mvtx.weight(V3InstrCount::count(logicp->nodep(), false));
            weightMappings[childCluster] += mvtx.weight();
        }
        UINFO(0, "Encountered " << impureCount << " logic vertices with side-effects, this will deteriorate performance");
        UINFO(2, "Impure cluster count = " << impureClusters.size());
    }

    for (auto& it : clusterMappings) {
        if (it->size() != 1) {
            for (auto id : *it) {
                weightMappings[clusterMappings[id].get()] += weightMappings[it.get()] / it->size();
            }
        }
    }

    // Build color map for visualization
    std::string colors[10] = { "crimson", "darkgoldenrod3", "cornsilk1", "deepskyblue", "chartreuse2", "forestgreen", "cyan"};
    std::unordered_map<const void*, std::string> colorMap;

    // {
    //     GraphStreamUnordered sinkOrder{moveGraph.get(), GraphWay::REVERSE};
    //     while (const V3GraphVertex* const vtxp = sinkOrder.nextp()) {
    //         auto* mvtxp = static_cast<const OrderMoveVertex*>(vtxp);
    //         OrderLogicVertex* const logicp = mvtxp->logicp();
    //         uint32_t clusterCounter = 0;
    //         for (auto& it : clusterMappings) {
    //             if (it.get() == mvtxp->userp()) {
    //                 // assign color of this cluster id to the corresponding vertices
    //                 colorMap.emplace((void*)mvtxp, colors[clusterCounter]);
    //                 break;
    //             }
    //             clusterCounter++;
    //         }
    //     }
    //     moveGraph->dumpDotFile(v3Global.debugFilename("repcut_ordermt_movegraph_clusters") + ".dot", false, &colorMap);
    // }

    {
        uint32_t checkCounter = 0;
        GraphStreamUnordered graphWalk{moveGraph.get(), GraphWay::REVERSE};
        while (const V3GraphVertex* vtxp = graphWalk.nextp()) {
            const OrderMoveVertex* mvtx = static_cast<const OrderMoveVertex*>(vtxp);
            if (const auto* it = mvtx->logicp()) {
                checkCounter++;
            }
        }
        UINFO(2, "Actually counted " << checkCounter << " checked vertices");
        UINFO(2, "Count of move graph = " << moveGraph->vertices().size());
    }

    {
        for (V3GraphVertex& vtx : moveGraph->vertices()) {
            OrderMoveVertex& mvtx = static_cast<OrderMoveVertex&>(vtx);
            if (impureClusters.find(static_cast<std::unordered_set<uint32_t>*>(mvtx.userp())) == impureClusters.end()) {
                if (!deepPurityCheck(mvtx.logicp()->nodep(), true)) {
                    UINFO(2, "Found impure that was not marked in impureClusters!!");
                }
            }
        }
    }


    // propagate impure edges to contraced hypergraph vertices;
    {
        uint32_t nodeCount = 0;
        std::vector<std::unique_ptr<std::unordered_set<uint32_t>>> fixedGroups;
        std::unordered_map<std::unordered_set<uint32_t>*, uint32_t> groupMappings;
        std::unordered_map<uint32_t, uint32_t> coneMappings;
        for (auto& it : impureClusters) {
            bool found = false;
            for (auto& group : fixedGroups) {
                for (uint32_t sinkId : (*it)) {
                    if (auto inGroup = group->find(sinkId); inGroup != group->end()) {
                        group->insert(it->begin(), it->end());
                        found = true;
                        break;
                    }
                }
                if (found) {
                    break;
                }
            }
            if (!found) {
                fixedGroups.emplace_back(std::make_unique<std::unordered_set<uint32_t>>(*it));
            }
        }

        mergeGroups(fixedGroups);
        for (auto& group : fixedGroups) {
            groupMappings.emplace(group.get(), nodeCount++);
        }

        for (int i = 0; i < coneCount; ++i) {
            bool found = false;
            for (auto& group : fixedGroups) {
                if (auto inGroup = group->find(i); inGroup != group->end()) {
                    coneMappings.emplace(i, groupMappings[group.get()]);
                    found = true;
                    break;
                }
            }
            if (!found) {
                coneMappings.emplace(i, nodeCount++);
            }
        }

        UINFO(2, "Node count = " << nodeCount);
        UINFO(2, "Computed " << fixedGroups.size() << " groups of impure sinks");

        // for (auto& group : fixedGroups) {
        //     UINFO(2, "Group maps to " << groupMappings[group.get()]);
        //     for (uint32_t id : *group) {
        //         UINFO(2, "    includes " << id);
        //     }
        // }

        std::vector<std::unique_ptr<std::unordered_set<uint32_t>>> newClusterMappings;
        std::unordered_map<std::unordered_set<uint32_t>*, uint64_t> newWeightMappings;
        uint32_t new_edge_vertex_counts = 0;

        std::unordered_map<std::unordered_set<uint32_t>*, std::unordered_set<uint32_t>*> oldToNewClusters;

        std::unordered_set<uint32_t> tmpSet;
        for (auto& it : clusterMappings) {
            tmpSet.clear();
            for (uint32_t id : *it) {
                tmpSet.emplace(coneMappings[id]);
            }

            bool found = false;
            for (auto& newCluster : newClusterMappings) {
                if (newCluster->size() == tmpSet.size()) {
                    bool checked = true;
                    for (uint32_t id : tmpSet) {
                        if (auto inGroup = newCluster->find(id); inGroup == newCluster->end()) {
                            checked = false;
                            break;
                        }
                    }
                    if (checked) {
                        found = true;
                        oldToNewClusters.emplace(it.get(), newCluster.get());
                        break;
                    }
                }
            }
            if (!found) {
                if (tmpSet.size() > 1) {
                    new_edge_vertex_counts += tmpSet.size();
                }
                newClusterMappings.emplace_back(std::make_unique<std::unordered_set<uint32_t>>(tmpSet));
                oldToNewClusters.emplace(it.get(), newClusterMappings.back().get());
            }
        }
        UINFO(2, "Mapped " << clusterMappings.size() << " to " << oldToNewClusters.size() << " clusters");

        for (auto& it : clusterMappings) {
            newWeightMappings[oldToNewClusters[it.get()]] += weightMappings[it.get()];
        }

        for (V3GraphVertex& vtx : moveGraph->vertices()) {
            OrderMoveVertex& mvtx = static_cast<OrderMoveVertex&>(vtx);
            mvtx.userp(oldToNewClusters[static_cast<std::unordered_set<uint32_t>*>(mvtx.userp())]);
        }

        clusterMappings = std::move(newClusterMappings);
        weightMappings = std::move(newWeightMappings);
        coneCount = nodeCount;
        edge_vertex_counts = new_edge_vertex_counts;
    }

    {
        for (V3GraphVertex& vtx : moveGraph->vertices()) {
            OrderMoveVertex& mvtx = static_cast<OrderMoveVertex&>(vtx);
            std::unordered_set<uint32_t>* cluster = static_cast<std::unordered_set<uint32_t>*>(mvtx.userp());
            if (!deepPurityCheck(mvtx.logicp()->nodep(), false) && cluster->size() != 1) {
                UINFO(2, "Found impure cluster that is not contracted to one!");
                for (uint32_t id : *cluster) {
                    UINFO(2, "    id " << id);
                }
            }
        }
    }

    UINFO(2, "Starting on hypergraph stuff");

    // Here we partition the hypergraph
    std::unordered_map<uint32_t, mt_kahypar_partition_id_t> conePartitionIds;
    {
        mt_kahypar_error_t error{};

        const mt_kahypar_partition_id_t k = std::min(((int)coneCount), v3Global.opt.threads());
        UINFO(2, "Splitting into " << k << " blocks (" << (clusterMappings.size() - coneCount) << " hyperedges)");

        // Initialize
        mt_kahypar_initialize(
                std::thread::hardware_concurrency() /* use all available cores */,
                true /* activate interleaved NUMA allocation policy */ );
        mt_kahypar_context_t* context = mt_kahypar_context_from_preset(DEFAULT);

        const double imbalance = 0.3;
        // In the following, we partition a hypergraph into two blocks
        // with an allowed imbalance of 3% and optimize the connective metric (KM1)
        mt_kahypar_set_partitioning_parameters(context,
          k /* number of blocks */, imbalance /* imbalance parameter */,
          KM1 /* objective function */);

        mt_kahypar_set_seed(42 /* seed */);

        // Enable logging
        mt_kahypar_status_t status =
        mt_kahypar_set_context_parameter(context, VERBOSE, "1", &error);
        UASSERT(status == SUCCESS, "Could not enable kahypar logging: " << error.msg);

        const mt_kahypar_hypernode_id_t num_vertices = coneCount;
        std::unique_ptr<mt_kahypar_hypernode_weight_t[]> hypernode_weights = std::make_unique<mt_kahypar_hypernode_weight_t[]>(num_vertices);
        for (auto& it : clusterMappings) {
            if (it->size() == 1) {
                hypernode_weights[*(it->begin())] = weightMappings[it.get()];
            }
        }
        // std::fill(hypernode_weights.get(), hypernode_weights.get() + num_vertices, 1);
        const mt_kahypar_hyperedge_id_t num_edges = clusterMappings.size() - coneCount;

        std::unique_ptr<mt_kahypar_hyperedge_weight_t[]> hyperedge_weights = std::make_unique<mt_kahypar_hyperedge_weight_t[]>(num_edges);

        // assign edge weights

        // assign edge indices based on clusters
        std::unique_ptr<size_t[]> hyperedge_indices = std::make_unique<size_t[]>(num_edges + 1);
        hyperedge_indices[0] = 0;
        std::unique_ptr<mt_kahypar_hypernode_id_t[]> hyperedges = std::make_unique<mt_kahypar_hypernode_id_t[]>(edge_vertex_counts);

        uint32_t edge_index_counter = 0;
        uint32_t edge = 0;
        // skip sink ids and iterate over the clusters with more than 1 sink id
        for (auto it = std::next(clusterMappings.begin(), coneCount); it != clusterMappings.end(); ++it) {
            hyperedge_weights[edge] = weightMappings[(*it).get()]; // + extraWeightMappings[(*it).get()];
            for (auto clusterIdx : *(*it).get()) {
                hyperedges[edge_index_counter] = clusterIdx;
                ++edge_index_counter;
            }
            hyperedge_indices[++edge] = edge_index_counter;
        }
        UINFO(2, "Ended at edge " << edge);

        // create hypergraph
        mt_kahypar_hypergraph_t hypergraph = mt_kahypar_create_hypergraph(
                context, num_vertices, num_edges,
                hyperedge_indices.get(), hyperedges.get(),
                hyperedge_weights.get(), hypernode_weights.get(), &error);
        UASSERT(hypergraph.hypergraph != nullptr, "Could not create hypergraph" << error.msg);

        // partition hypergraph
        mt_kahypar_partitioned_hypergraph_t partitioned_hg = mt_kahypar_partition(hypergraph, context, &error);
        UASSERT(partitioned_hg.partitioned_hg != nullptr, "Could not partition hypergraph" << error.msg);

        // auto partition = std::make_unique<mt_kahypar_partition_id_t[]>(mt_kahypar_num_hypernodes(hypergraph));
        // mt_kahypar_get_partition(partitioned_hg, partition.get());

        // enumerate blocks
        // std::unordered_map<mt_kahypar_partition_id_t, std::unordered_set<uint64_t>> clusterBlocks;
        for (mt_kahypar_hypernode_id_t node = 0; node < mt_kahypar_num_hypernodes(hypergraph); ++node) {
            mt_kahypar_partition_id_t block_id = mt_kahypar_block_id(partitioned_hg, node);
            conePartitionIds.emplace(node, block_id);
            // if (auto clusterSet = clusterBlocks.find(block_id); clusterSet != clusterBlocks.end()) {
            //     clusterSet->second.emplace(node);
            // } else {
            //     clusterBlocks.emplace(block_id, std::unordered_set<uint64_t>{node});
            // }
        }

        // for (auto it : clusterBlocks) {
        //     for (auto it2 : it.second) {
        //         UINFO(2, "Block " << it.first << " contains node " << it2);
        //     }
        // }

        mt_kahypar_free_context(context);
        mt_kahypar_free_hypergraph(hypergraph);
        mt_kahypar_free_partitioned_hypergraph(partitioned_hg);
    }

    for (OrderMoveVertex* seed : sinks) {
        const std::unordered_set<uint32_t>* cluster = static_cast<std::unordered_set<uint32_t>*>(seed->userp());
        const int partitionId = conePartitionIds[(*static_cast<std::unordered_set<uint32_t>*>(seed->userp())->begin())];
        // UINFO(2, "Partition id: " << partitionId);
        seed->userp(new HyperMergeInfo{partitionId});
        for (V3GraphEdge& vtxEdge : seed->inEdges()) {
            vtxEdge.user(partitionId);
            // UINFO(2, "Edge id: " << vtxEdge.user());
        }
    }

    uint64_t replicatedInstrCount = 0;
    uint64_t totalReplicatedInstrCount = 0;

    // clone vertices into partitions
    UINFO(2, "Start cloning...");
    uint32_t cloneCount = 0;
    {
        std::set<int> partition_ids;
        // iterate backwards through scheduling graph
        // NOTE: we mutate the graph here so new vertices will be skipped,
        // but this is fine because this graph iterator needs to skip the
        // cloned vertices anyways
        GraphStreamUnordered sinkOrder{moveGraph.get(), GraphWay::REVERSE};
        while (const V3GraphVertex* vtxp = sinkOrder.nextp()) {
            auto* mvtxp = static_cast<const OrderMoveVertex*>(vtxp);
            const OrderLogicVertex* logicp = mvtxp->logicp();
            // collect partition ids in output edges
            partition_ids.clear();
            for (const V3GraphEdge& vtxEdge : mvtxp->outEdges()) {
                partition_ids.emplace(vtxEdge.user());
            }

            // if more than 1, clone (n - 1) times
            if (partition_ids.size() > 1) {
                cloneCount += 1;
                // UINFO(2, "Oop, Needs splitting!!");
                if (!deepPurityCheck(logicp->nodep(), true)) {
                    // log impure nodes verbose!!
                    UINFO(0, "IMPURE DETECTED ON PARTITION EDGE!");
                    for (uint32_t id : partition_ids) {
                        UINFO(2, "   both on partition " << id);
                    }
                } else {
                    replicatedInstrCount += V3InstrCount::count(logicp->nodep(), false);
                    for (auto it = std::next(partition_ids.begin(), 1); it != partition_ids.end(); ++it) {
                        int partitionId = *it;
                        totalReplicatedInstrCount += V3InstrCount::count(logicp->nodep(), false);
                        // deep clone AST (ignore impure nodes)
                        AstNode* clonedLogic = logicp->nodep()->cloneTreePure(false);
                        // walk up tree to previous AstActive
                        AstNode* parent = logicp->nodep()->backp();
                        while (parent && !VN_IS(parent, Active)) {
                            parent = parent->backp();
                        }
                        AstActive* origActive = VN_AS(parent, Active);
                        // TODO: replace senTrees later when propagating renaming
                        AstActive* newActivep = new AstActive{logicp->nodep()->fileline(), "", origActive->sentreep()};

                        newActivep->addStmtsp(clonedLogic);
                        logicp->scopep()->addBlocksp(newActivep);
                        logicp->m_lbs->emplace_back(logicp->scopep(), newActivep);

                        OrderLogicVertex* newLogicVtx = new OrderLogicVertex{orderGraph.get(), logicp->scopep(), logicp->domainp(), logicp->hybridp(), clonedLogic, logicp->m_lbs};
                        OrderMoveVertex* newMoveVtx = new OrderMoveVertex{*moveGraph, newLogicVtx, newLogicVtx->domainp()};

                        // visit and store all variable writes in HyperMergeInfo
                        // (rename based on partition id, variable will be unique per partition)
                        // UINFO(2, "Assign new HyperMergeInfo");
                        newMoveVtx->userp(new HyperMergeInfo{partitionId, true});

                        // UINFO(2, "Rerouting edges!");
                        // reroute edges based on partition
                        for (V3GraphEdge* const vtxEdge : const_cast<OrderMoveVertex*>(mvtxp)->outEdges().unlinkable()) {
                            if (vtxEdge->user() == partitionId) {
                                vtxEdge->relinkFromp(newMoveVtx);
                            }
                        }

                        // UINFO(2, "Copying inEdges");
                        // copy all input edges to this clone
                        for (const V3GraphEdge& vtxEdge : mvtxp->inEdges()) {
                            V3GraphEdge* newEdge = vtxEdge.clone(moveGraph.get(), vtxEdge.fromp(), newMoveVtx);
                            newEdge->user(partitionId);
                        }
                        // UINFO(2, "Done!");
                    }
                }
            }

            if (partition_ids.size()) {
                const_cast<OrderMoveVertex*>(mvtxp)->userp(new HyperMergeInfo{*partition_ids.begin()});
                // set user on edges to partition id
                for (V3GraphEdge& vtxEdge : const_cast<OrderMoveVertex*>(mvtxp)->inEdges()) {
                    vtxEdge.user(*partition_ids.begin());
                }
            }
        }
    }
    // moveGraph->dumpDotFile(v3Global.debugFilename("repcut_cloned_tree_before_renaming") + ".dot", false, &colorMap);
    UINFO(2, moveGraph->vertices().size() << " vertices in new graph after cloning " << cloneCount << " vertices");


    // determine which variables create data races for being in different cones
    UINFO(2, "Determine data races");
    {
        std::unordered_map<AstVarScope*, std::unordered_set<int>> coneVarCounter;
        GraphStreamUnordered sinkOrder{moveGraph.get(), GraphWay::FORWARD};
        while (const V3GraphVertex* const vtxp = sinkOrder.nextp()) {
            auto* mvtxp = static_cast<const OrderMoveVertex*>(vtxp);
            OrderLogicVertex* const logicp = mvtxp->logicp();
            const HyperMergeInfo* infop = static_cast<const HyperMergeInfo*>(mvtxp->userp());

            if (AstNode* const rootp = logicp->nodep()) {
                rootp->foreach([&nbaReadWrites, &coneVarCounter, infop](AstNodeVarRef* nodep) {
                    AstVar* varp = nodep->varp();
                    if (varp && nodep->access().isReadOrRW() && nbaReadWrites.find(nodep->varScopep()) != nbaReadWrites.end()) {
                        coneVarCounter[nodep->varScopep()].emplace(infop->partitionId());
                    }
                });
            }
        }
        // remove all safe variables
        for (auto it = coneVarCounter.begin(); it != coneVarCounter.end(); ) {
            if (it->second.size() < 2) {
                it = coneVarCounter.erase(it);
            } else {
                ++it;
            }
        }
        UINFO(2, "There are " << coneVarCounter.size() << " problematic varScopes");
        // for (auto it : coneVarCounter) {
        //     UINFO(2, it.first->name() << " will cause a data race");
        // }
    }

    std::unordered_map<int, std::unordered_map<AstVar*, std::pair<AstVar*, bool>>> varMappings;
    // Create shadow variables to create single ownership per cone over variables
    UINFO(2, "Create shadow variable stub");
    {
        // create new variable or take existing

        // attach to new AstAlwaysPre

        // attach alwayspre to active, but which one???
    }


    // propagate variable renaming
    UINFO(2, "Start rename propagation");
    {
        std::unordered_map<int, std::unordered_map<AstSenTree*, AstSenTree*>> senMappings;

        // iterate forwards through scheduling graph
        GraphStreamUnordered sinkOrder{moveGraph.get(), GraphWay::FORWARD};
        while (const V3GraphVertex* vtxp = sinkOrder.nextp()) {
            const auto* mvtxp = static_cast<const OrderMoveVertex*>(vtxp);
            HyperMergeInfo* infop = const_cast<HyperMergeInfo*>(static_cast<HyperMergeInfo*>(mvtxp->userp()));
            std::unordered_map<AstVar*, std::pair<AstVar*, bool>>& mapping = varMappings[infop->partitionId()];

            AstNode* parent = mvtxp->logicp()->nodep()->backp();
            while (parent && !VN_IS(parent, Active)) {
                parent = parent->backp();
            }
            AstActive* origActive = VN_AS(parent, Active);
            if (sentreeNeedsCheck(origActive->sentreep(), &mapping)) {
                UINFO(2, "IMPORTANT - Sentree needs updating!!");
            }

            // merge renaming info with all parents' renaming data
            if (infop->isClone()) {
                // UINFO(2, "Next CLONE!");
                // create new AstSenTree or reference existing
                HypergraphRenameVisitor visitor{mvtxp->logicp()->nodep(), infop->partitionId(), true, &mapping};
            } else {
                // UINFO(2, "Next ORIG");
                // simply check with parent to see which variables got renamed
                if (mapping.size() > 0) {
                    // UINFO(2, "Change detected!");
                    HypergraphRenameVisitor visitor{mvtxp->logicp()->nodep(), infop->partitionId(), false, &mapping};
                }
            }
        }
    }
    UINFO(2, "Done editing AST");

    UINFO(2, "Started with an estimate of " << originalInstrCount << " instructions");
    UINFO(2, "Performed replication of an estimated " << replicatedInstrCount << " instructions");
    UINFO(2, "Total replication cost is estimated to be " << totalReplicatedInstrCount << " instructions");

    // TODO: check for original AstAlways to have changed AstSenTree -> important!!

    // clean up userp in OrderMoveVertex
    // for (V3GraphVertex& vtx : moveGraph->vertices()) {
    //     const HyperMergeInfo* infop = static_cast<HyperMergeInfo*>(vtx.userp());
    //     if (infop) {
    //         VL_DO_DANGLING(delete infop, infop);
    //         vtx.userp(nullptr);
    //     }
    // }

}

} // namespace V3Hypergraph
