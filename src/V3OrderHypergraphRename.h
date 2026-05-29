
class DeepPurityVisitor final : public VNVisitor {
    bool m_pure = true;
    bool m_printimpurity = true;

    void visit(AstNode* nodep) {
        m_pure = m_pure && nodep->isPure();
        if (m_printimpurity) {
            nodep->purityCheck();
        }
        iterateChildren(nodep);
    }

public:
    DeepPurityVisitor(AstNode* nodep, bool printImpurity)
      : m_printimpurity{printImpurity} {
        iterate(nodep);
    }

    bool purity() const { return m_pure; }
};

bool deepPurityCheck(AstNode* nodep, bool printImpurity) {
    return DeepPurityVisitor(nodep, printImpurity).purity();
}

class HypergraphRenameVisitor final : public VNVisitor {

    // STATE - across all visitors
    std::unordered_map<AstVar*, std::pair<AstVar*, bool>>* m_varMappings;
    int m_partitionId;
    bool m_renameWrites;

    // STATE - for current visit position (use VL_RESTORER)
    //
    // nothing yet

    void visit(AstNodeVarRef* nodep) override {
        if (!nodep->varp()) {
            UINFO(2, "VarRef without valid Var found - WARNINGGG");
        } else {
            // UINFO(2, "Encountered var           " << nodep->varp()->shortName());
            if (nodep->access() == VAccess::READ) {
                auto it = m_varMappings->find(nodep->varp());
                if (it != m_varMappings->end() && !it->second.second) {
                    AstVarScope* vscp = nodep->varScopep();
                    if (!vscp) {
                        UINFO(2, "VarRef without VarScope! - WARNINNGG");
                    } else {
                        // UINFO(2, "Found read mapping for " << nodep->varp()->shortName());
                        // rename
                        FileLine* const flp = vscp->fileline();
                        AstScope* const scopep = vscp->scopep();

                        // CHECK: Does a VarScope already exist for the renamed variable?
                        AstVarScope* existingVarscp = nullptr;
                        for (AstVarScope* checkVscp = scopep->varsp(); checkVscp; checkVscp = VN_AS(checkVscp->nextp(), VarScope)) {
                            if (checkVscp->varp() == it->second.first) {
                                existingVarscp = checkVscp;
                                break;
                            }
                        }

                        if (existingVarscp) {
                            // UINFO(2, "Existing varscope!");
                            nodep->varScopep(existingVarscp);
                        } else {
                            AstVarScope* const newVarscp = new AstVarScope{flp, scopep, it->second.first};
                            scopep->addVarsp(newVarscp);
                            nodep->varScopep(newVarscp);
                        }
                        nodep->varp(it->second.first);
                    }
                }
            } else if (nodep->access() == VAccess::WRITE || nodep->access() == VAccess::READWRITE) {
                AstVarScope* vscp = nodep->varScopep();
                if (!vscp) {
                    UINFO(2, "VarRef without VarScope! - WARNINGGG");
                } else {
                    // rename
                    FileLine* const flp = vscp->fileline();
                    AstScope* const scopep = vscp->scopep();

                    // create new AstVarScope and add to mappings
                    AstNodeModule* const modp = scopep->modp();

                    std::pair<AstVar*, bool>& varp = (*m_varMappings)[vscp->varp()];
                    if (!varp.first) {
                        if (!m_renameWrites) {
                            m_varMappings->erase(vscp->varp());
                            return;
                        }

                        const std::string name = "__repcut__" + std::to_string(m_partitionId) + vscp->varp()->shortName();
                        // UINFO(2, "Renaming to " << name);
                        varp.first = new AstVar{flp, vscp->varp()->varType(), name, vscp->dtypep()};
                        modp->addStmtsp(varp.first);
                    } else {
                        // UINFO(2, "Found write mapping for " << nodep->varp()->shortName());
                        if (!m_renameWrites) {
                            // UINFO(2, "Hiding " << varp.first->shortName());
                            varp.second = true;
                            return;
                        }
                    }
                    // if (varp.second) {
                    //     UINFO(2, "Found hidden variable again!");
                    // }
                    varp.second = false;

                    // CHECK: Does a VarScope already exist for the renamed variable?
                    AstVarScope* existingVarscp = nullptr;
                    for (AstVarScope* checkVscp = scopep->varsp(); checkVscp; checkVscp = VN_AS(checkVscp->nextp(), VarScope)) {
                        if (checkVscp->varp() == varp.first) {
                            existingVarscp = checkVscp;
                            break;
                        }
                    }

                    if (existingVarscp) {
                        // UINFO(2, "Existing varscope!");
                        nodep->varScopep(existingVarscp);
                    } else {
                        AstVarScope* const newVarscp = new AstVarScope{flp, scopep, varp.first};
                        scopep->addVarsp(newVarscp);
                        nodep->varScopep(newVarscp);
                    }
                    nodep->varp(varp.first);
                }
            } else {
                UINFO(2, "Unknown variable stuff!!!");
            }
        }
    }

    void visit(AstSenTree* nodep) override {
        UINFO(2, "Found a sentree!!!");
        iterateChildren(nodep);
    }

    //----------------------
    void visit(AstNode* nodep) override { iterateChildren(nodep); }

public:
    // TODO: add parent merge option
    // TODO: only change astactive sentree if variable name was changed (should be pretty much always)
    explicit HypergraphRenameVisitor(AstNode* nodep, int partitionId, bool renameWrites, std::unordered_map<AstVar*, std::pair<AstVar*, bool>>* varMappings)
        : m_varMappings{varMappings},
          m_renameWrites(renameWrites),
          m_partitionId{partitionId} {
            iterate(nodep);
        }
};


class SenTreeCheck final : public VNVisitor {
    bool m_needsChange = false;
    std::unordered_map<AstVar*, std::pair<AstVar*, bool>>* m_varMappings;

    void visit(AstNodeVarRef* nodep) override {
        auto it = m_varMappings->find(nodep->varp());
        m_needsChange = m_needsChange || (it != m_varMappings->end() && !it->second.second);
    }

    void visit(AstNode* nodep) {
        iterateChildren(nodep);
    }

public:
    SenTreeCheck(AstNode* nodep, std::unordered_map<AstVar*, std::pair<AstVar*, bool>>* varMappings)
        : m_varMappings{varMappings} {
        iterate(nodep);
    }

    bool needsChange() const { return m_needsChange; }
};

bool sentreeNeedsCheck(AstSenTree* sentreep, std::unordered_map<AstVar*, std::pair<AstVar*, bool>>* varMappings) {
    if (!sentreep) return false;

    // Collect all variables referenced in the sensitivity tree
    std::unordered_set<AstVar*> senTreeVars;
    sentreep->foreach([&senTreeVars](const AstNodeVarRef* refp) {
        // if (refp->varScopep()) {
        senTreeVars.insert(refp->varp());
        // UINFO(2, "Variable!!!" << refp->varp()->shortName());
        // }
    });

    // Now check which of these variables need renaming
    bool result = false;
    for (AstVar* varp : senTreeVars) {
        auto it = varMappings->find(varp);
        if (it != varMappings->end() && !it->second.second) {
            // This variable was renamed, so the sensitivity tree needs updating
            result = true;
            UINFO(2, "Sensitivity tree references renamed variable: " << varp->shortName());
            // You may need to create a new sensitivity tree or update references
        }
    }

    return result;
    // return SenTreeCheck(nodep, varMappings).needsChange();
}
