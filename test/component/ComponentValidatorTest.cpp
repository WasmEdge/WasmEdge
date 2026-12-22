// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "ast/component/component.h"
#include "ast/component/type.h"
#include "loader/loader.h"
#include "validator/component_value_decode.h"
#include "validator/validator.h"

#include <gtest/gtest.h>

#include <array>

namespace {

using namespace WasmEdge;
using namespace std::literals;

Configure Conf = []() {
  Configure C;
  C.addProposal(Proposal::Component);
  return C;
}();

TEST(ComponentValidatorTest, InstantiateArgMismatch) {
  // Test mismatched instantiation arguments.
  //
  //   1.  Missing argument.
  //   2.  Type mismatch.
  //   3.  Imported component missing argument.

  // Missing argument.
  {
    AST::Component::Component Comp;
    // Add both sections first, then access by index to avoid invalidation.
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::InstanceSection>();
    auto &CompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections()[0]);
    auto &InstSec =
        std::get<AST::Component::InstanceSection>(Comp.getSections()[1]);

    CompSec.getContent() = std::make_unique<AST::Component::Component>();
    CompSec.getContent()->getSections().emplace_back();
    CompSec.getContent()
        ->getSections()
        .back()
        .emplace<AST::Component::ImportSection>();
    auto &ImpSec = std::get<AST::Component::ImportSection>(
        CompSec.getContent()->getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "f";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    InstSec.getContent().emplace_back();
    AST::Component::InstantiateArg<AST::Component::SortIndex> Arg;
    Arg.getName() = "g";
    Arg.getIndex().getSort().setSortType(AST::Component::Sort::SortType::Func);
    Arg.getIndex().setIdx(0);
    InstSec.getContent().back().setInstantiateArgs(0U, {Arg});

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Type mismatch.
  {
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::InstanceSection>();
    auto &CompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections()[0]);
    auto &InstSec =
        std::get<AST::Component::InstanceSection>(Comp.getSections()[1]);

    CompSec.getContent() = std::make_unique<AST::Component::Component>();
    CompSec.getContent()->getSections().emplace_back();
    CompSec.getContent()
        ->getSections()
        .back()
        .emplace<AST::Component::ImportSection>();
    auto &ImpSec = std::get<AST::Component::ImportSection>(
        CompSec.getContent()->getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "f";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    InstSec.getContent().emplace_back();
    AST::Component::InstantiateArg<AST::Component::SortIndex> Arg;
    Arg.getName() = "f";
    Arg.getIndex().getSort().setSortType(
        AST::Component::Sort::SortType::Component);
    Arg.getIndex().setIdx(0);
    InstSec.getContent().back().setInstantiateArgs(0U, {Arg});

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // type 0: (component (import "x" (value bool)))
    // import "C" (component (type 0))   ;; component 0 — imported, no raw AST
    // instance (instantiate 0)          ;; FAIL — no arg supplied for "x"
    // The value bound avoids type indices in the inner component-type scope.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::InstanceSection>();

    // type 0: ComponentType `(component (import "x" (value bool)))`.
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections()[0]);
    std::vector<AST::Component::ComponentDecl> Decls;
    AST::Component::ImportDecl ImpDecl;
    ImpDecl.getName() = "x";
    ImpDecl.getExternDesc().setValueBound(
        ComponentValType{ComponentTypeCode::Bool});
    AST::Component::ComponentDecl CD;
    CD.setImport(std::move(ImpDecl));
    Decls.push_back(std::move(CD));
    AST::Component::ComponentType CT;
    CT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setComponentType(std::move(CT));

    // import "C" (component (type 0)) — gives component 0.
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections()[1]);
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "C";
    ImpSec.getContent().back().getDesc().setComponentTypeIdx(0);

    // instance (instantiate 0) — no args supplied.
    auto &InstSec =
        std::get<AST::Component::InstanceSection>(Comp.getSections()[2]);
    InstSec.getContent().emplace_back();
    InstSec.getContent().back().setInstantiateArgs(
        0U, AST::Component::Instance::InstantiateArgs{});

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

// DefValType validation tests

TEST(ComponentValidatorTest, OwnBorrowType) {
  // Test own and borrow types.
  //
  //   1.  Own must reference resource type.
  //   2.  Own with valid resource.
  //   3.  Borrow must reference resource type.
  //   4.  Own out of bounds.

  {
    // type 0 = FuncType, type 1 = own(0) -> FAIL (own must refer to resource)
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    // type 0: FuncType (not a resource)
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());

    // type 1: own(0) -- index 0 is a FuncType, not a resource
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setOwn(AST::Component::OwnTy{0});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // type 0 = ResourceType, type 1 = own(0) -> PASS
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    // type 0: ResourceType
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setResourceType(AST::Component::ResourceType());

    // type 1: own(0) -- index 0 is a resource
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setOwn(AST::Component::OwnTy{0});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // type 0 = FuncType, type 1 = borrow(0) -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    // type 0: FuncType (not a resource)
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());

    // type 1: borrow(0) -- index 0 is a FuncType, not a resource
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setBorrow(AST::Component::BorrowTy{0});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // type 0 = own(99) with no preceding types -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setOwn(AST::Component::OwnTy{99});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, MalformedDefValTypeRejected) {
  // Test malformed defined value types.
  //
  //   1.  Empty record rejected.
  //   2.  Empty variant rejected.
  //   3.  Empty tuple rejected.
  //   4.  Empty flags rejected.
  //   5.  Flags too many rejected.
  //   6.  Empty enum rejected.
  //   7.  Duplicate record field rejected.

  {
    // record with empty LabelTypes -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setRecord(AST::Component::RecordTy{});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // variant with empty Cases -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setVariant(AST::Component::VariantTy{});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // tuple with empty Types -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setTuple(AST::Component::TupleTy{});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // flags with empty Labels -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setFlags(AST::Component::FlagsTy{});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // flags with 33 labels -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    AST::Component::FlagsTy F;
    for (int I = 0; I < 33; ++I) {
      F.Labels.push_back("flag-" + std::to_string(I));
    }
    DVT.setFlags(std::move(F));
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // enum with empty Labels -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setEnum(AST::Component::EnumTy{});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // record with two fields named "x" -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    AST::Component::RecordTy Rec;
    Rec.LabelTypes.emplace_back("x"s, ComponentValType(ComponentTypeCode::U32));
    Rec.LabelTypes.emplace_back("x"s, ComponentValType(ComponentTypeCode::U32));
    DVT.setRecord(std::move(Rec));
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, FuncType) {
  // Test function types.
  //
  //   1.  Duplicate param name.
  //   2.  Param not kebab case.
  //   3.  Borrow in result rejected.
  //   4.  Valid params.

  {
    // (type (func (param "x" u32) (param "x" u64)))  -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::FuncType FT;
    std::vector<AST::Component::LabelValType> Params;
    Params.emplace_back("x"s, ComponentValType(ComponentTypeCode::U32));
    Params.emplace_back("x"s, ComponentValType(ComponentTypeCode::U64));
    FT.setParamList(std::move(Params));
    TypeSec.getContent().back().setFuncType(std::move(FT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (func (param "NOT_KEBAB" u32)))  -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::FuncType FT;
    std::vector<AST::Component::LabelValType> Params;
    Params.emplace_back("NOT_KEBAB"s, ComponentValType(ComponentTypeCode::U32));
    FT.setParamList(std::move(Params));
    TypeSec.getContent().back().setFuncType(std::move(FT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (resource))        ;; type 0
    // (type (func (result (borrow 0))))  -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    // Type 0: resource
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setResourceType(AST::Component::ResourceType());

    // Type 1: (borrow 0)
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType BorrowDVT;
    BorrowDVT.setBorrow(AST::Component::BorrowTy{0});
    TypeSec.getContent().back().setDefValType(std::move(BorrowDVT));

    // Type 2: func with borrow in result
    TypeSec.getContent().emplace_back();
    AST::Component::FuncType FT;
    FT.setResult(ComponentValType(1));
    TypeSec.getContent().back().setFuncType(std::move(FT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (func (param "name" u32) (param "age" u64) (result u32)))  -> PASS
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::FuncType FT;
    std::vector<AST::Component::LabelValType> Params;
    Params.emplace_back("name"s, ComponentValType(ComponentTypeCode::U32));
    Params.emplace_back("age"s, ComponentValType(ComponentTypeCode::U64));
    FT.setParamList(std::move(Params));
    FT.setResult(ComponentValType(ComponentTypeCode::U32));
    TypeSec.getContent().back().setFuncType(std::move(FT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, TypeBounds) {
  // Test type bounds.
  //
  //   1.  Sub resource import is resource type.
  //   2.  Eq type bound out of bounds.
  //   3.  Eq type bound propagates resource.

  {
    // (component
    //   (import "r" (type (sub resource)))   ;; type 0 = abstract resource
    //   (type (own 0))                        ;; VALID: own refs resource
    // )
    AST::Component::Component Comp;

    // Import section with (sub resource) type bound
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "r";
    ImpSec.getContent()
        .back()
        .getDesc()
        .setTypeBound(); // sub resource (Eq=false)

    // Type section with own(0)
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setOwn(AST::Component::OwnTy{0});
    TypeSec.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // (import "t" (type (eq 99)))   ;; no type 99 -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "t";
    ImpSec.getContent().back().getDesc().setTypeBound(99); // eq 99

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (component
    //   (type (resource))                 ;; type 0 = resource
    //   (import "r" (type (eq 0)))        ;; type 1 = alias of resource
    //   (type (own 1))                    ;; VALID: own refs aliased resource
    // )

    // Type section first: define resource
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setResourceType(AST::Component::ResourceType());

    // Import section: eq alias to type 0
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "r";
    ImpSec.getContent().back().getDesc().setTypeBound(0); // eq 0

    // Another type section: own(1) -- the aliased resource
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec2 =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec2.getContent().emplace_back();
    AST::Component::DefValType DVT;
    DVT.setOwn(AST::Component::OwnTy{1});
    TypeSec2.getContent().back().setDefValType(std::move(DVT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

// Declaration validation tests

TEST(ComponentValidatorTest, InstanceTypeExports) {
  // Test the exports of instance types.
  //
  //   1.  Instance type export sub resource valid.
  //   2.  Instance type export eq resource propagates.
  //   3.  Instance type duplicate export name.
  //   4.  Instance type export case fold conflict.
  //   5.  Instance type export constructor allowed.
  //   6.  Instance type method name conflict.
  //   7.  Instance type export func type out of bounds.

  {
    // (type (instance
    //   (export "r" (type (sub resource)))   ;; type 0 = resource
    //   (type (borrow 0))                    ;; PASS: borrow refs resource
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;

    // export "r" (type (sub resource))
    AST::Component::ExportDecl Exp;
    Exp.getName() = "r";
    Exp.getExternDesc().setTypeBound(); // sub resource
    AST::Component::InstanceDecl D0;
    D0.setExport(std::move(Exp));
    Decls.push_back(std::move(D0));

    // type (borrow 0) — references the resource from export
    auto DT = std::make_unique<AST::Component::DefType>();
    AST::Component::DefValType DVT;
    DVT.setBorrow(AST::Component::BorrowTy{0});
    DT->setDefValType(std::move(DVT));
    AST::Component::InstanceDecl D1;
    D1.setType(std::move(DT));
    Decls.push_back(std::move(D1));

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // (type (instance
    //   (export "r" (type (sub resource))) ;; type 0 = resource
    //   (export "s" (type (eq 0)))         ;; type 1 = eq resource
    //   (type (own 1))                     ;; PASS: own refs propagated
    //   resource
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;

    // export "r" (type (sub resource))
    AST::Component::ExportDecl Exp0;
    Exp0.getName() = "r";
    Exp0.getExternDesc().setTypeBound(); // sub resource
    AST::Component::InstanceDecl D0;
    D0.setExport(std::move(Exp0));
    Decls.push_back(std::move(D0));

    // export "s" (type (eq 0))
    AST::Component::ExportDecl Exp1;
    Exp1.getName() = "s";
    Exp1.getExternDesc().setTypeBound(0); // eq 0
    AST::Component::InstanceDecl D1;
    D1.setExport(std::move(Exp1));
    Decls.push_back(std::move(D1));

    // type (own 1)
    auto OwnDT = std::make_unique<AST::Component::DefType>();
    AST::Component::DefValType DVT;
    DVT.setOwn(AST::Component::OwnTy{1});
    OwnDT->setDefValType(std::move(DVT));
    AST::Component::InstanceDecl D2;
    D2.setType(std::move(OwnDT));
    Decls.push_back(std::move(D2));

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // (type (instance
    //   (export "x" (func))
    //   (export "x" (func))   ;; FAIL: duplicate export name
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;
    for (int I = 0; I < 2; ++I) {
      AST::Component::ExportDecl Exp;
      Exp.getName() = "x";
      Exp.getExternDesc().setFuncTypeIdx(0);
      AST::Component::InstanceDecl D;
      D.setExport(std::move(Exp));
      Decls.push_back(std::move(D));
    }

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (instance
    //   (export "foo" (func))
    //   (export "foo-BAR" (func))  ;; OK: distinct
    //   (export "FOO" (func))       ;; FAIL: case-folds to existing "foo"
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;
    for (const auto *N : {"foo", "foo-BAR", "FOO"}) {
      AST::Component::ExportDecl Exp;
      Exp.getName() = N;
      Exp.getExternDesc().setFuncTypeIdx(0);
      AST::Component::InstanceDecl D;
      D.setExport(std::move(Exp));
      Decls.push_back(std::move(D));
    }

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (instance
    //   (export "foo" (type (sub resource)))       ;; local type 0
    //   (type (own 0))                             ;; local type 1
    //   (type (func (result (own 0))))             ;; local type 2
    //   (export "[constructor]foo" (func (type 2))) ;; OK: strongly-unique pair
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;
    {
      AST::Component::ExportDecl Exp;
      Exp.getName() = "foo";
      Exp.getExternDesc().setTypeBound();
      AST::Component::InstanceDecl D;
      D.setExport(std::move(Exp));
      Decls.push_back(std::move(D));
    }
    {
      auto DT = std::make_unique<AST::Component::DefType>();
      AST::Component::DefValType OwnDVT;
      OwnDVT.setOwn(AST::Component::OwnTy{0});
      DT->setDefValType(std::move(OwnDVT));
      AST::Component::InstanceDecl D;
      D.setType(std::move(DT));
      Decls.push_back(std::move(D));
    }
    {
      auto DT = std::make_unique<AST::Component::DefType>();
      AST::Component::FuncType FT;
      FT.setResult(ComponentValType(1));
      DT->setFuncType(std::move(FT));
      AST::Component::InstanceDecl D;
      D.setType(std::move(DT));
      Decls.push_back(std::move(D));
    }
    {
      AST::Component::ExportDecl Exp;
      Exp.getName() = "[constructor]foo";
      Exp.getExternDesc().setFuncTypeIdx(2);
      AST::Component::InstanceDecl D;
      D.setExport(std::move(Exp));
      Decls.push_back(std::move(D));
    }

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // (type (instance
    //   (export "foo" (func))
    //   (export "[method]foo.foo" (func))   ;; FAIL: L and [*]L.L conflict
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;
    for (const auto *N : {"foo", "[method]foo.foo"}) {
      AST::Component::ExportDecl Exp;
      Exp.getName() = N;
      Exp.getExternDesc().setFuncTypeIdx(0);
      AST::Component::InstanceDecl D;
      D.setExport(std::move(Exp));
      Decls.push_back(std::move(D));
    }

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (instance
    //   (export "f" (func (type 99))) ;; FAIL: no type 99 in instance scope
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;
    AST::Component::ExportDecl ExpDecl;
    ExpDecl.getName() = "f";
    ExpDecl.getExternDesc().setFuncTypeIdx(99);
    AST::Component::InstanceDecl D;
    D.setExport(std::move(ExpDecl));
    Decls.push_back(std::move(D));

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, TopLevelExportNames) {
  // Test top-level export names.
  //
  //   1.  Top level duplicate export name.
  //   2.  Top level export case fold conflict.

  {
    // (component
    //   (import "i0" (func (type 0)))
    //   (export "foo" (func 0))
    //   (export "foo" (func 0))     ;; FAIL: duplicate
    // )
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "i0";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ExportSection>();
    auto &ExpSec =
        std::get<AST::Component::ExportSection>(Comp.getSections().back());
    for (int I = 0; I < 2; ++I) {
      AST::Component::Export Ex;
      Ex.getName() = "foo";
      Ex.getSortIndex().getSort().setIsCore(false);
      Ex.getSortIndex().getSort().setSortType(
          AST::Component::Sort::SortType::Func);
      Ex.getSortIndex().setIdx(0);
      ExpSec.getContent().push_back(std::move(Ex));
    }

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (component
    //   (import "i0" (func (type 0)))
    //   (export "foo" (func 0))
    //   (export "FOO" (func 0))   ;; FAIL: case-folds to existing "foo"
    // )
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "i0";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ExportSection>();
    auto &ExpSec =
        std::get<AST::Component::ExportSection>(Comp.getSections().back());
    for (const auto *N : {"foo", "FOO"}) {
      AST::Component::Export Ex;
      Ex.getName() = N;
      Ex.getSortIndex().getSort().setIsCore(false);
      Ex.getSortIndex().getSort().setSortType(
          AST::Component::Sort::SortType::Func);
      Ex.getSortIndex().setIdx(0);
      ExpSec.getContent().push_back(std::move(Ex));
    }

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, ComponentTypeImports) {
  // Test the imports of component types.
  //
  //   1.  Component type duplicate import name.
  //   2.  Component type annotated name needs func.

  {
    // (type (component
    //   (import "f" (func))
    //   (import "f" (func))   ;; FAIL: duplicate import name
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::ComponentDecl> Decls;
    for (int I = 0; I < 2; ++I) {
      AST::Component::ImportDecl Imp;
      Imp.getName() = "f";
      Imp.getExternDesc().setFuncTypeIdx(0);
      AST::Component::ComponentDecl CD;
      CD.setImport(std::move(Imp));
      Decls.push_back(std::move(CD));
    }

    AST::Component::ComponentType CT;
    CT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setComponentType(std::move(CT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (component
    //   (import "[method]r.m" (instance))   ;; FAIL: annotated name on non-func
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::ComponentDecl> Decls;
    AST::Component::ImportDecl Imp;
    Imp.getName() = "[method]r.m";
    Imp.getExternDesc().setInstanceTypeIdx(0);
    AST::Component::ComponentDecl CD;
    CD.setImport(std::move(Imp));
    Decls.push_back(std::move(CD));

    AST::Component::ComponentType CT;
    CT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setComponentType(std::move(CT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, TypeAliasExport) {
  // Test type aliases of exports.
  //
  //   1.  Component type alias export resolves.
  //   2.  Instance type alias export resolves.
  //   3.  Component type alias export missing.

  {
    // An alias export in a component type body sees the sub-exports of an
    // earlier exported instance.
    // (type (component
    //   (type (;0;) (instance (export "xx" (type (sub resource)))))
    //   (export "x" (instance (type 0)))
    //   (alias export 0 "xx" (type (;1;)))    ;; needs instance 0 to expose
    //   "xx"
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::ComponentDecl> Decls;

    // type 0: (instance (export "xx" (type (sub resource))))
    auto InnerDT = std::make_unique<AST::Component::DefType>();
    {
      AST::Component::ExportDecl InnerExp;
      InnerExp.getName() = "xx";
      InnerExp.getExternDesc().setTypeBound(); // sub resource
      AST::Component::InstanceDecl InnerD;
      InnerD.setExport(std::move(InnerExp));
      std::vector<AST::Component::InstanceDecl> InnerDecls;
      InnerDecls.push_back(std::move(InnerD));
      AST::Component::InstanceType InnerIT;
      InnerIT.setDecl(std::move(InnerDecls));
      InnerDT->setInstanceType(std::move(InnerIT));
    }
    AST::Component::InstanceDecl D0;
    D0.setType(std::move(InnerDT));
    AST::Component::ComponentDecl CD0;
    CD0.setInstance(std::move(D0));
    Decls.push_back(std::move(CD0));

    // export "x" (instance (type 0))  — instance 0
    AST::Component::ExportDecl Exp;
    Exp.getName() = "x";
    Exp.getExternDesc().setInstanceTypeIdx(0);
    AST::Component::InstanceDecl D1;
    D1.setExport(std::move(Exp));
    AST::Component::ComponentDecl CD1;
    CD1.setInstance(std::move(D1));
    Decls.push_back(std::move(CD1));

    // alias export 0 "xx" (type) — consumes "xx" from instance 0
    AST::Component::Alias A;
    A.setTargetType(AST::Component::Alias::TargetType::Export);
    A.getSort().setIsCore(false);
    A.getSort().setSortType(AST::Component::Sort::SortType::Type);
    A.setExport(0, "xx");
    AST::Component::InstanceDecl D2;
    D2.setAlias(std::move(A));
    AST::Component::ComponentDecl CD2;
    CD2.setInstance(std::move(D2));
    Decls.push_back(std::move(CD2));

    AST::Component::ComponentType CT;
    CT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setComponentType(std::move(CT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // The same alias inside an instance type body.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::InstanceDecl> Decls;

    // type 0: (instance (export "xx" (type (sub resource))))
    auto InnerDT = std::make_unique<AST::Component::DefType>();
    {
      AST::Component::ExportDecl InnerExp;
      InnerExp.getName() = "xx";
      InnerExp.getExternDesc().setTypeBound();
      AST::Component::InstanceDecl InnerD;
      InnerD.setExport(std::move(InnerExp));
      std::vector<AST::Component::InstanceDecl> InnerDecls;
      InnerDecls.push_back(std::move(InnerD));
      AST::Component::InstanceType InnerIT;
      InnerIT.setDecl(std::move(InnerDecls));
      InnerDT->setInstanceType(std::move(InnerIT));
    }
    AST::Component::InstanceDecl D0;
    D0.setType(std::move(InnerDT));
    Decls.push_back(std::move(D0));

    // export "x" (instance (type 0))
    AST::Component::ExportDecl Exp;
    Exp.getName() = "x";
    Exp.getExternDesc().setInstanceTypeIdx(0);
    AST::Component::InstanceDecl D1;
    D1.setExport(std::move(Exp));
    Decls.push_back(std::move(D1));

    // alias export 0 "xx" (type)
    AST::Component::Alias A;
    A.setTargetType(AST::Component::Alias::TargetType::Export);
    A.getSort().setIsCore(false);
    A.getSort().setSortType(AST::Component::Sort::SortType::Type);
    A.setExport(0, "xx");
    AST::Component::InstanceDecl D2;
    D2.setAlias(std::move(A));
    Decls.push_back(std::move(D2));

    AST::Component::InstanceType IT;
    IT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(std::move(IT));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // Aliasing an export that the exported instance does not expose fails.
    // (type (component
    //   (type (;0;) (instance (export "xx" (type (sub resource)))))
    //   (export "x" (instance (type 0)))
    //   (alias export 0 "yy" (type))   ;; FAIL: instance 0 has "xx", not "yy"
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    std::vector<AST::Component::ComponentDecl> Decls;

    auto InnerDT = std::make_unique<AST::Component::DefType>();
    {
      AST::Component::ExportDecl InnerExp;
      InnerExp.getName() = "xx";
      InnerExp.getExternDesc().setTypeBound();
      AST::Component::InstanceDecl InnerD;
      InnerD.setExport(std::move(InnerExp));
      std::vector<AST::Component::InstanceDecl> InnerDecls;
      InnerDecls.push_back(std::move(InnerD));
      AST::Component::InstanceType InnerIT;
      InnerIT.setDecl(std::move(InnerDecls));
      InnerDT->setInstanceType(std::move(InnerIT));
    }
    AST::Component::InstanceDecl D0;
    D0.setType(std::move(InnerDT));
    AST::Component::ComponentDecl CD0;
    CD0.setInstance(std::move(D0));
    Decls.push_back(std::move(CD0));

    AST::Component::ExportDecl Exp;
    Exp.getName() = "x";
    Exp.getExternDesc().setInstanceTypeIdx(0);
    AST::Component::InstanceDecl D1;
    D1.setExport(std::move(Exp));
    AST::Component::ComponentDecl CD1;
    CD1.setInstance(std::move(D1));
    Decls.push_back(std::move(CD1));

    AST::Component::Alias A;
    A.setTargetType(AST::Component::Alias::TargetType::Export);
    A.getSort().setIsCore(false);
    A.getSort().setSortType(AST::Component::Sort::SortType::Type);
    A.setExport(0, "yy");
    AST::Component::InstanceDecl D2;
    D2.setAlias(std::move(A));
    AST::Component::ComponentDecl CD2;
    CD2.setInstance(std::move(D2));
    Decls.push_back(std::move(CD2));

    AST::Component::ComponentType CT;
    CT.setDecl(std::move(Decls));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setComponentType(std::move(CT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, CoreModuleType) {
  // Test core module types.
  //
  //   1.  Func type out of bounds.
  //   2.  Valid import export.

  {
    // (type (module
    //   (import "m" "f" (func (type 99)))   ;; FAIL: no core type 99
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    auto &CoreTypeSec =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

    std::vector<AST::Component::CoreModuleDecl> ModDecls;
    AST::Component::CoreImportDecl CImp;
    CImp.getModuleName() = "m";
    CImp.getName() = "f";
    CImp.getImportDesc().setTypeIndex(99);
    AST::Component::CoreModuleDecl MD;
    MD.setImport(std::move(CImp));
    ModDecls.push_back(std::move(MD));

    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setModuleType(std::move(ModDecls));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (module
    //   (type (func))                       ;; core type 0
    //   (import "m" "f" (func (type 0)))    ;; core func 0
    //   (export "g" (func (type 0)))        ;; core func 1
    // ))
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    auto &CoreTypeSec =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

    std::vector<AST::Component::CoreModuleDecl> ModDecls;

    // core type (func)
    auto CDT = std::make_unique<AST::Component::CoreDefType>();
    std::vector<AST::SubType> STs;
    STs.emplace_back();
    STs.back().getCompositeType().setFunctionType(AST::FunctionType());
    CDT->setSubTypes(std::move(STs));
    AST::Component::CoreModuleDecl D0;
    D0.setType(std::move(CDT));
    ModDecls.push_back(std::move(D0));

    // import "m" "f" (func (type 0))
    AST::Component::CoreImportDecl CImp;
    CImp.getModuleName() = "m";
    CImp.getName() = "f";
    CImp.getImportDesc().setTypeIndex(0);
    AST::Component::CoreModuleDecl D1;
    D1.setImport(std::move(CImp));
    ModDecls.push_back(std::move(D1));

    // export "g" (func (type 0))
    AST::Component::CoreExportDecl CExp;
    CExp.getName() = "g";
    CExp.getImportDesc().setTypeIndex(0);
    AST::Component::CoreModuleDecl D2;
    D2.setExport(std::move(CExp));
    ModDecls.push_back(std::move(D2));

    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setModuleType(std::move(ModDecls));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

// Duplicate-name validation tests for instances/instantiate

TEST(ComponentValidatorTest, InstanceDuplicateNames) {
  // Test duplicate names in instances.
  //
  //   1.  Core instantiate duplicate arg name.
  //   2.  Instantiate duplicate arg name.
  //   3.  Instance inline export duplicate name.

  {
    // (core module $M)    ;; empty core module
    // (core instance (instantiate $M (with "m" (instance 0))
    //                                (with "m" (instance 0))))  ;; FAIL: dup
    //                                arg
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreModuleSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreInstanceSection>();
    auto &CoreInstSec =
        std::get<AST::Component::CoreInstanceSection>(Comp.getSections()[1]);

    CoreInstSec.getContent().emplace_back();
    AST::Component::InstantiateArg<uint32_t> Arg1;
    Arg1.getName() = "m";
    Arg1.getIndex() = 0;
    AST::Component::InstantiateArg<uint32_t> Arg2;
    Arg2.getName() = "m";
    Arg2.getIndex() = 0;
    CoreInstSec.getContent().back().setInstantiateArgs(
        0U, {std::move(Arg1), std::move(Arg2)});

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (component $C (import "f" (func)))
    // (import "g" (func))
    // (instance (instantiate $C (with "f" (func 0))
    //                           (with "f" (func 0))))  ;; FAIL: dup arg
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::InstanceSection>();
    auto &CompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections()[0]);
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections()[1]);
    auto &InstSec =
        std::get<AST::Component::InstanceSection>(Comp.getSections()[2]);

    // Inner component with `(import "f" (func))`.
    CompSec.getContent() = std::make_unique<AST::Component::Component>();
    CompSec.getContent()->getSections().emplace_back();
    CompSec.getContent()
        ->getSections()
        .back()
        .emplace<AST::Component::ImportSection>();
    auto &InnerImpSec = std::get<AST::Component::ImportSection>(
        CompSec.getContent()->getSections().back());
    InnerImpSec.getContent().emplace_back();
    InnerImpSec.getContent().back().getName() = "f";
    InnerImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    // Outer `(import "g" (func))` -> func 0.
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "g";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    // Instantiate component 0 with two args named "f".
    InstSec.getContent().emplace_back();
    AST::Component::InstantiateArg<AST::Component::SortIndex> Arg1;
    Arg1.getName() = "f";
    Arg1.getIndex().getSort().setSortType(AST::Component::Sort::SortType::Func);
    Arg1.getIndex().setIdx(0);
    AST::Component::InstantiateArg<AST::Component::SortIndex> Arg2;
    Arg2.getName() = "f";
    Arg2.getIndex().getSort().setSortType(AST::Component::Sort::SortType::Func);
    Arg2.getIndex().setIdx(0);
    InstSec.getContent().back().setInstantiateArgs(
        0U, {std::move(Arg1), std::move(Arg2)});

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (import "g" (func))                       ;; func 0
    // (instance (export "x" (func 0))
    //           (export "x" (func 0)))           ;; FAIL: duplicate export name
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::InstanceSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections()[0]);
    auto &InstSec =
        std::get<AST::Component::InstanceSection>(Comp.getSections()[1]);

    // import "g" (func) -> func 0
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "g";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    // Inline-export instance with two exports both named "x".
    AST::Component::InlineExport E1;
    E1.getName() = "x";
    E1.getSortIdx().getSort().setSortType(AST::Component::Sort::SortType::Func);
    E1.getSortIdx().setIdx(0);
    AST::Component::InlineExport E2;
    E2.getName() = "x";
    E2.getSortIdx().getSort().setSortType(AST::Component::Sort::SortType::Func);
    E2.getSortIdx().setIdx(0);
    InstSec.getContent().emplace_back();
    InstSec.getContent().back().setInlineExports(
        {std::move(E1), std::move(E2)});

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

// Canonical built-in validation tests

// Helper: build a Component with a single ResourceType in type index 0.
inline AST::Component::Component makeCompWithLocalResource() {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setResourceType(AST::Component::ResourceType{});
  return Comp;
}

// Helper: append a CanonSection with a single canonical to the component.
inline AST::Component::CanonSection &
appendCanonSection(AST::Component::Component &Comp) {
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CanonSection>();
  return std::get<AST::Component::CanonSection>(Comp.getSections().back());
}

inline AST::Component::CanonOpt mkOpt(ComponentCanonOptCode Code,
                                      uint32_t Idx = 0) {
  AST::Component::CanonOpt O;
  O.setCode(Code);
  O.setIndex(Idx);
  return O;
}

// Helper: build a Component with an imported component func (func index 0).
inline AST::Component::Component makeCompWithImportedFunc() {
  AST::Component::Component Comp;
  // Need a FuncType at type index 0.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setFuncType(AST::Component::FuncType());
  // Import a func of that type.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::ImportSection>();
  auto &ImpSec =
      std::get<AST::Component::ImportSection>(Comp.getSections().back());
  ImpSec.getContent().emplace_back();
  ImpSec.getContent().back().getName() = "f";
  ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);
  return Comp;
}

// Helper: build a Component with a resource (type 0), a FuncType (type 1),
// and a core func allocated via resource.new 0 (core func index 0).
inline AST::Component::Component makeCompWithCoreFuncAndFuncType() {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  // Type 0: ResourceType (local).
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setResourceType(AST::Component::ResourceType{});
  // Type 1: (func (param "p" u32) (result u32)), which lift-flattens to
  // [i32] -> [i32] like the resource.new core func below.
  AST::Component::FuncType FT;
  std::vector<AST::Component::LabelValType> Params;
  Params.emplace_back("p", ComponentValType(ComponentTypeCode::U32));
  FT.setParamList(std::move(Params));
  FT.setResult(ComponentValType(ComponentTypeCode::U32));
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setFuncType(std::move(FT));
  // Canon section: allocate core func 0 via resource.new 0.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CanonSection>();
  auto &CanonSec =
      std::get<AST::Component::CanonSection>(Comp.getSections().back());
  AST::Component::Canonical ResNew;
  ResNew.setOpCode(ComponentCanonOpCode::Resource__new);
  ResNew.setIndex(0); // resource at type 0
  CanonSec.getContent().emplace_back(std::move(ResNew));
  return Comp;
}

TEST(ComponentValidatorTest, CanonResourceNew) {
  // Test canon resource.new.
  //
  //   1.  Local passes.
  //   2.  Type index OOB fails.
  //   3.  Non resource fails.
  //   4.  Imported fails.
  //   5.  Rejects options.

  // Local passes.
  {
    auto Comp = makeCompWithLocalResource();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__new);
    C.setIndex(0); // type index 0 = local resource
    CanonSec.getContent().emplace_back(std::move(C));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  // Type index OOB fails.
  {
    AST::Component::Component Comp;
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__new);
    C.setIndex(0); // no type section → index 0 is out of bounds
    CanonSec.getContent().emplace_back(std::move(C));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Non resource fails.
  {
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    // Type 0: FuncType, not a resource.
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());

    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__new);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // resource.new requires a LOCAL resource; imported resources are rejected.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "r";
    ImpSec.getContent().back().getDesc().setTypeBound(); // (sub resource)
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__new);
    C.setIndex(0); // imported resource at type 0
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Rejects options.
  {
    auto Comp = makeCompWithLocalResource();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__new);
    C.setIndex(0);
    C.setOptions({mkOpt(ComponentCanonOptCode::Encode_UTF8)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, CanonResourceRep) {
  // Test canon resource.rep.
  //
  //   1.  Local passes.
  //   2.  Type index OOB fails.
  //   3.  Non resource fails.
  //   4.  Imported fails.

  // Local passes.
  {
    auto Comp = makeCompWithLocalResource();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__rep);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  // Type index OOB fails.
  {
    AST::Component::Component Comp;
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__rep);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Non resource fails.
  {
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__rep);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // resource.rep requires a LOCAL resource; imported resources are rejected.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "r";
    ImpSec.getContent().back().getDesc().setTypeBound(); // (sub resource)
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__rep);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, CanonResourceDrop) {
  // Test canon resource.drop.
  //
  //   1.  Local passes.
  //   2.  Imported passes.
  //   3.  Non resource fails.
  //   4.  Type index OOB fails.
  //   5.  Rejects options.

  // Local passes.
  {
    auto Comp = makeCompWithLocalResource();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__drop);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // Import a resource via a type import bound to (sub resource).
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "r";
    ImpSec.getContent().back().getDesc().setTypeBound(); // (sub resource)
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__drop);
    C.setIndex(0); // the imported type now occupies type index 0
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  // Non resource fails.
  {
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__drop);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Type index OOB fails.
  {
    AST::Component::Component Comp;
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__drop);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Rejects options.
  {
    auto Comp = makeCompWithLocalResource();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Resource__drop);
    C.setIndex(0);
    C.setOptions({mkOpt(ComponentCanonOptCode::Memory, 0)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, CanonLower) {
  // Test canon lower.
  //
  //   1.  Valid func index passes.
  //   2.  Func index out of bounds fails.
  //   3.  Rejects post return.
  //   4.  Rejects callback.
  //   5.  Realloc without memory fails.

  // Valid func index passes.
  {
    auto Comp = makeCompWithImportedFunc();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lower);
    C.setIndex(0); // component func 0 exists
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  // Func index out of bounds fails.
  {
    AST::Component::Component Comp;
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lower);
    C.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Rejects post return.
  {
    auto Comp = makeCompWithImportedFunc();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lower);
    C.setIndex(0);
    C.setOptions({mkOpt(ComponentCanonOptCode::PostReturn, 0)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Rejects callback.
  {
    auto Comp = makeCompWithImportedFunc();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lower);
    C.setIndex(0);
    // Async included to satisfy structural rule;
    // site-whitelist should still reject callback on Lower.
    C.setOptions({mkOpt(ComponentCanonOptCode::Async),
                  mkOpt(ComponentCanonOptCode::Callback, 0)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Realloc without memory fails.
  {
    auto Comp = makeCompWithImportedFunc();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lower);
    C.setIndex(0);
    C.setOptions({mkOpt(ComponentCanonOptCode::Realloc, 0)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, CanonLift) {
  // Test canon lift.
  //
  //   1.  Core func index out of bounds fails.
  //   2.  Type index out of bounds fails.
  //   3.  Non func type fails.
  //   4.  Valid passes.
  //   5.  With post return passes.

  {
    // No core funcs; index 0 is out of bounds.
    AST::Component::Component Comp;
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lift);
    C.setIndex(0);
    C.setTargetIndex(0);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Fixture provides core func 0 and types 0 (resource), 1 (func). Target
    // index 2 is out of bounds.
    auto Comp = makeCompWithCoreFuncAndFuncType();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical Lift;
    Lift.setOpCode(ComponentCanonOpCode::Lift);
    Lift.setIndex(0);       // core func 0 exists
    Lift.setTargetIndex(2); // no type at index 2
    CanonSec.getContent().emplace_back(std::move(Lift));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Target type 0 is a ResourceType, not a FuncType.
    auto Comp = makeCompWithCoreFuncAndFuncType();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical Lift;
    Lift.setOpCode(ComponentCanonOpCode::Lift);
    Lift.setIndex(0);
    Lift.setTargetIndex(0); // type 0 is ResourceType
    CanonSec.getContent().emplace_back(std::move(Lift));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Happy path: core func 0 + FuncType at type 1.
    auto Comp = makeCompWithCoreFuncAndFuncType();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical Lift;
    Lift.setOpCode(ComponentCanonOpCode::Lift);
    Lift.setIndex(0);
    Lift.setTargetIndex(1); // type 1 is FuncType
    CanonSec.getContent().emplace_back(std::move(Lift));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // Type 1 lift-flattens to [i32] -> [i32], so post-return must be
    // [i32] -> [], which the resource.drop core func 1 is.
    auto Comp = makeCompWithCoreFuncAndFuncType();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical Drop;
    Drop.setOpCode(ComponentCanonOpCode::Resource__drop);
    Drop.setIndex(0); // resource at type 0 -> core func 1, sig [i32] -> []
    CanonSec.getContent().emplace_back(std::move(Drop));
    AST::Component::Canonical Lift;
    Lift.setOpCode(ComponentCanonOpCode::Lift);
    Lift.setIndex(
        0); // $callee = core func 0 (resource.new), sig [i32] -> [i32]
    Lift.setTargetIndex(1);
    Lift.setOptions({mkOpt(ComponentCanonOptCode::PostReturn, 1)});
    CanonSec.getContent().emplace_back(std::move(Lift));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

// Start section validation

TEST(ComponentValidatorTest, Start) {
  // Test the start section.
  //
  //   1.  Func index out of bounds rejected.
  //   2.  Arg arity mismatch rejected.
  //   3.  Valid empty func passes.

  {
    // start (func 99) ;; FAIL — no func at index 99
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::StartSection>();
    auto &StartSec =
        std::get<AST::Component::StartSection>(Comp.getSections().back());
    StartSec.getContent().getFunctionIndex() = 99;
    StartSec.getContent().getResult() = 0;

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // type 0: FuncType ([] -> [])
    // import "f" (func (type 0))   ;; func 0
    // start (func 0) (arg 0) result=0   ;; FAIL — func has 0 params but 1 arg
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::StartSection>();

    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections()[0]);
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());

    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections()[1]);
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "f";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    auto &StartSec =
        std::get<AST::Component::StartSection>(Comp.getSections()[2]);
    StartSec.getContent().getFunctionIndex() = 0;
    StartSec.getContent().getArguments().push_back(0U);
    StartSec.getContent().getResult() = 0;

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // type 0: FuncType ([] -> [])
    // import "f" (func (type 0))   ;; func 0
    // start (func 0) result=0   ;; PASS
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::StartSection>();

    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections()[0]);
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());

    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections()[1]);
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "f";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    auto &StartSec =
        std::get<AST::Component::StartSection>(Comp.getSections()[2]);
    StartSec.getContent().getFunctionIndex() = 0;
    StartSec.getContent().getResult() = 0;

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

// Annotated-name resource in scope

TEST(ComponentValidatorTest, AnnotatedNameResource) {
  // Test annotated resource names.
  //
  //   1.  Annotated name missing resource rejected.
  //   2.  In scope passes.

  {
    // type 0: FuncType
    // import "[constructor]missing" (func (type 0))   ;; FAIL — no "missing"
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();

    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections()[0]);
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(AST::Component::FuncType());

    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections()[1]);
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "[constructor]missing";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // import "r" (type (sub resource))          ;; resource "r" → type 0
    // type 1: (borrow 0)
    // type 2: (func (param "self" (borrow 0)))
    // import "[method]r.f" (func (type 2))      ;; PASS — proper method shape
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();

    auto &ImpSec0 =
        std::get<AST::Component::ImportSection>(Comp.getSections()[0]);
    ImpSec0.getContent().emplace_back();
    ImpSec0.getContent().back().getName() = "r";
    ImpSec0.getContent().back().getDesc().setTypeBound();

    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections()[1]);
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType BorrowDVT;
    BorrowDVT.setBorrow(AST::Component::BorrowTy{0});
    TypeSec.getContent().back().setDefValType(std::move(BorrowDVT));
    TypeSec.getContent().emplace_back();
    AST::Component::FuncType MethodFT;
    std::vector<AST::Component::LabelValType> Params;
    Params.emplace_back("self"s, ComponentValType(1));
    MethodFT.setParamList(std::move(Params));
    TypeSec.getContent().back().setFuncType(std::move(MethodFT));

    auto &ImpSec1 =
        std::get<AST::Component::ImportSection>(Comp.getSections()[2]);
    ImpSec1.getContent().emplace_back();
    ImpSec1.getContent().back().getName() = "[method]r.f";
    ImpSec1.getContent().back().getDesc().setFuncTypeIdx(2);

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

// Resource destructor signature

TEST(ComponentValidatorTest, ResourceDestructor) {
  // Test resource destructors.
  //
  //   1.  Out of bounds.
  //   2.  Resource no destructor valid.
  //   3.  Signature wrong shape.
  //   4.  Signature correct.

  {
    // (type (resource (dtor (func 99))))  -- no core funcs defined -> FAIL
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    AST::Component::ResourceType RT;
    RT.getDestructor() = 99;
    TypeSec.getContent().back().setResourceType(std::move(RT));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (type (resource))  -- no destructor -> PASS
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setResourceType(AST::Component::ResourceType());

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // type 0: resource (no dtor)
    // canon resource.rep 0  -> core:func 0 with signature [i32] -> [i32]
    // type 1: resource (dtor = core:func 0)  ;; FAIL — dtor must be [i32] -> []
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec0 =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    // type 0: resource (no dtor)
    TypeSec0.getContent().emplace_back();
    TypeSec0.getContent().back().setResourceType(
        AST::Component::ResourceType{});

    // canon resource.rep on type 0 -> core:func 0, signature [i32] -> [i32].
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CanonSection>();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical Rep;
    Rep.setOpCode(ComponentCanonOpCode::Resource__rep);
    Rep.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(Rep));

    // type 1: resource with dtor = core:func 0.
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec1 =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    AST::Component::ResourceType BadDtor;
    BadDtor.getDestructor() = 0U;
    TypeSec1.getContent().emplace_back();
    TypeSec1.getContent().back().setResourceType(std::move(BadDtor));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // type 0: resource (no dtor)
    // canon resource.drop 0  -> core:func 0 with signature [i32] -> []
    // type 1: resource (dtor = core:func 0)  ;; PASS — dtor signature matches
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec0 =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec0.getContent().emplace_back();
    TypeSec0.getContent().back().setResourceType(
        AST::Component::ResourceType{});

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CanonSection>();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical Drop;
    Drop.setOpCode(ComponentCanonOpCode::Resource__drop);
    Drop.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(Drop));

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec1 =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    AST::Component::ResourceType GoodDtor;
    GoodDtor.getDestructor() = 0U;
    TypeSec1.getContent().emplace_back();
    TypeSec1.getContent().back().setResourceType(std::move(GoodDtor));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

// Core-export alias tag support

TEST(ComponentValidatorTest, CoreAliasCoreExportTagPasses) {
  // (core module $M
  //   (type (func))
  //   (tag (type 0))
  //   (export "t" (tag 0)))
  // (core instance $i (instantiate $M))
  // (alias core export $i "t" (core tag $t))   ;; PASS
  Configure ConfTag;
  ConfTag.addProposal(Proposal::Component);

  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CoreModuleSection>();
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CoreInstanceSection>();
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::AliasSection>();

  // Inner core module: `(type (func)) (tag (type 0)) (export "t" (tag 0))`.
  auto &ModSec =
      std::get<AST::Component::CoreModuleSection>(Comp.getSections()[0]);
  auto &Mod = ModSec.getContent();
  // Type 0: empty FunctionType.
  AST::SubType ST;
  ST.getCompositeType().setFunctionType(AST::FunctionType());
  Mod.getTypeSection().getContent().push_back(std::move(ST));
  // Tag 0: type index 0.
  AST::TagType Tag;
  Tag.setTypeIdx(0);
  Mod.getTagSection().getContent().push_back(std::move(Tag));
  // Export "t" (tag 0).
  AST::ExportDesc ED;
  ED.setExternalName("t");
  ED.setExternalType(ExternalType::Tag);
  ED.setExternalIndex(0);
  Mod.getExportSection().getContent().push_back(std::move(ED));

  // Core instance: instantiate module 0 (no args).
  auto &CoreInstSec =
      std::get<AST::Component::CoreInstanceSection>(Comp.getSections()[1]);
  CoreInstSec.getContent().emplace_back();
  CoreInstSec.getContent().back().setInstantiateArgs(
      0U, AST::Component::CoreInstance::InstantiateArgs{});

  // Alias core:export 0 "t" with sort = core:tag.
  auto &AliasSec =
      std::get<AST::Component::AliasSection>(Comp.getSections()[2]);
  AliasSec.getContent().emplace_back();
  auto &A = AliasSec.getContent().back();
  A.setTargetType(AST::Component::Alias::TargetType::CoreExport);
  A.getSort().setIsCore(true);
  A.getSort().setCoreSortType(AST::Component::Sort::CoreSortType::Tag);
  A.setExport(0U, "t");

  Validator::Validator V(ConfTag);
  ASSERT_TRUE(V.validate(Comp));
}

// Core instance memory index-type checking on instantiation

// Builds:
//   (core module $A (import "" "" (memory 1)))   ;; imports a 32-bit memory
//   (core module $B (memory (export "") <mem>))  ;; exports `Mem`
//   (core instance $b (instantiate $B))
//   (core instance $a (instantiate $A (with "" (instance $b))))
// so the provided memory's index type is checked against $A's import.
AST::Component::Component buildMemoryLinkComponent(const AST::MemoryType &Mem) {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CoreModuleSection>();
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CoreModuleSection>();
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CoreInstanceSection>();

  // Module 0 ($A): import a 32-bit memory.
  auto &ModA =
      std::get<AST::Component::CoreModuleSection>(Comp.getSections()[0])
          .getContent();
  AST::ImportDesc ImpA;
  ImpA.setModuleName("");
  ImpA.setExternalName("");
  ImpA.setExternalType(ExternalType::Memory);
  ImpA.getExternalMemoryType() = AST::MemoryType(AST::Limit(1));
  ModA.getImportSection().getContent().push_back(std::move(ImpA));

  // Module 1 ($B): define and export `Mem`.
  auto &ModB =
      std::get<AST::Component::CoreModuleSection>(Comp.getSections()[1])
          .getContent();
  ModB.getMemorySection().getContent().push_back(Mem);
  AST::ExportDesc EDB;
  EDB.setExternalName("");
  EDB.setExternalType(ExternalType::Memory);
  EDB.setExternalIndex(0);
  ModB.getExportSection().getContent().push_back(std::move(EDB));

  // Core instance 0: instantiate module 1 ($B).
  auto &CoreInstSec =
      std::get<AST::Component::CoreInstanceSection>(Comp.getSections()[2]);
  CoreInstSec.getContent().emplace_back();
  CoreInstSec.getContent().back().setInstantiateArgs(
      1U, AST::Component::CoreInstance::InstantiateArgs{});
  // Core instance 1: instantiate module 0 ($A) with instance 0 as arg "".
  AST::Component::InstantiateArg<uint32_t> Arg;
  Arg.getName() = "";
  Arg.getIndex() = 0U;
  CoreInstSec.getContent().emplace_back();
  CoreInstSec.getContent().back().setInstantiateArgs(0U, {Arg});
  return Comp;
}

// Helper: build a Component whose type 1 is `(func (param "s" string))`,
// which needs realloc when lifted and memory when lowered.
inline AST::Component::Component makeCompWithStringParamFunc() {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  // Type 0: ResourceType (local) — used to allocate core func 0.
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setResourceType(AST::Component::ResourceType{});
  // Type 1: FuncType with a string param.
  AST::Component::FuncType FT;
  std::vector<AST::Component::LabelValType> Params;
  Params.emplace_back("s", ComponentValType(ComponentTypeCode::String));
  FT.setParamList(std::move(Params));
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setFuncType(std::move(FT));
  // Canon section: register core func 0 via resource.new 0 so canon lift has
  // a target.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CanonSection>();
  auto &CanonSec =
      std::get<AST::Component::CanonSection>(Comp.getSections().back());
  AST::Component::Canonical ResNew;
  ResNew.setOpCode(ComponentCanonOpCode::Resource__new);
  ResNew.setIndex(0);
  CanonSec.getContent().emplace_back(std::move(ResNew));
  return Comp;
}

TEST(ComponentValidatorTest, CanonStringParamOptions) {
  // Test the options of canon functions with string parameters.
  //
  //   1.  Canon lift string param needs realloc.
  //   2.  Canon lower string param needs memory.

  {
    // Lifting a string param requires 'realloc', which the lift omits.
    auto Comp = makeCompWithStringParamFunc();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical Lift;
    Lift.setOpCode(ComponentCanonOpCode::Lift);
    Lift.setIndex(0);
    Lift.setTargetIndex(1);
    CanonSec.getContent().emplace_back(std::move(Lift));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Lowering a string param requires 'memory', which the lower omits.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    AST::Component::FuncType FT;
    std::vector<AST::Component::LabelValType> Params;
    Params.emplace_back("s", ComponentValType(ComponentTypeCode::String));
    FT.setParamList(std::move(Params));
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setFuncType(std::move(FT));
    // Import the func at index 0 so getFunc(0) returns the FuncType.
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "f";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical Lower;
    Lower.setOpCode(ComponentCanonOpCode::Lower);
    Lower.setIndex(0);
    CanonSec.getContent().emplace_back(std::move(Lower));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

// End-to-end canon-lift option checks through the loader and the validator.

TEST(ComponentValidatorTest, EndToEndCanonLiftOptions) {
  // Test canon lift options from binaries.
  //
  //   1.  End to end canon lift no memory rejected.
  //   2.  End to end canon lift no realloc rejected.

  {
    // The tuple result spills into the return area, but the lift omits
    // 'memory'.
    // (component
    //   (core module $m
    //     (memory (export "mem") 1)
    //     (func (export "g") (result i32) i32.const 16)
    //     (func (export "realloc") (param i32 i32 i32 i32) (result i32)
    //       i32.const 256))
    //   (core instance $i (instantiate $m))
    //   (alias core export $i "realloc" (core func $r))
    //   (alias core export $i "g" (core func $g))
    //   (type $tup (tuple u32 u32))
    //   (type $ft (func (result $tup)))
    //   (func (export "g") (type $ft)
    //     (canon lift (core func $g) (realloc $r))))
    std::array<WasmEdge::Byte, 205> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x51, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x02, 0x60, 0x00, 0x01,
        0x7f, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x03, 0x02,
        0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x15, 0x03, 0x03, 0x6d,
        0x65, 0x6d, 0x02, 0x00, 0x01, 0x67, 0x00, 0x00, 0x07, 0x72, 0x65, 0x61,
        0x6c, 0x6c, 0x6f, 0x63, 0x00, 0x01, 0x0a, 0x0c, 0x02, 0x04, 0x00, 0x41,
        0x10, 0x0b, 0x05, 0x00, 0x41, 0x80, 0x02, 0x0b, 0x00, 0x09, 0x04, 0x6e,
        0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00,
        0x00, 0x06, 0x13, 0x02, 0x00, 0x00, 0x01, 0x00, 0x07, 0x72, 0x65, 0x61,
        0x6c, 0x6c, 0x6f, 0x63, 0x00, 0x00, 0x01, 0x00, 0x01, 0x67, 0x07, 0x09,
        0x02, 0x6f, 0x02, 0x79, 0x79, 0x40, 0x00, 0x00, 0x00, 0x08, 0x08, 0x01,
        0x00, 0x00, 0x01, 0x01, 0x04, 0x00, 0x01, 0x0b, 0x07, 0x01, 0x00, 0x01,
        0x67, 0x01, 0x00, 0x00, 0x00, 0x37, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f,
        0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x09, 0x00,
        0x00, 0x02, 0x00, 0x01, 0x72, 0x01, 0x01, 0x67, 0x01, 0x06, 0x00, 0x11,
        0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69,
        0x01, 0x0b, 0x03, 0x02, 0x00, 0x03, 0x74, 0x75, 0x70, 0x01, 0x02, 0x66,
        0x74};

    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Wasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    EXPECT_FALSE(V.validate(*Comp));
  }

  {
    // The string param needs 'realloc', but the lift omits it.
    // (component
    //   (core module $m
    //     (memory (export "mem") 1)
    //     (func (export "sink") (param i32 i32) (result i32) local.get 1)
    //     (func (export "realloc") (param i32 i32 i32 i32) (result i32)
    //       i32.const 256))
    //   (core instance $i (instantiate $m))
    //   (alias core export $i "mem" (core memory $mem))
    //   (alias core export $i "sink" (core func $g))
    //   (type $ft (func (param "s" string) (result u32)))
    //   (func (export "sink") (type $ft)
    //     (canon lift (core func $g) (memory $mem))))
    std::array<WasmEdge::Byte, 213> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x56, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x02, 0x60, 0x02, 0x7f,
        0x7f, 0x01, 0x7f, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03,
        0x03, 0x02, 0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x18, 0x03,
        0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x04, 0x73, 0x69, 0x6e, 0x6b, 0x00,
        0x00, 0x07, 0x72, 0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x00, 0x01, 0x0a,
        0x0c, 0x02, 0x04, 0x00, 0x20, 0x01, 0x0b, 0x05, 0x00, 0x41, 0x80, 0x02,
        0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d,
        0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x12, 0x02, 0x00, 0x02, 0x01,
        0x00, 0x03, 0x6d, 0x65, 0x6d, 0x00, 0x00, 0x01, 0x00, 0x04, 0x73, 0x69,
        0x6e, 0x6b, 0x07, 0x08, 0x01, 0x40, 0x01, 0x01, 0x73, 0x73, 0x00, 0x79,
        0x08, 0x08, 0x01, 0x00, 0x00, 0x00, 0x01, 0x03, 0x00, 0x00, 0x0b, 0x0a,
        0x01, 0x00, 0x04, 0x73, 0x69, 0x6e, 0x6b, 0x01, 0x00, 0x00, 0x00, 0x39,
        0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
        0x61, 0x6d, 0x65, 0x01, 0x06, 0x00, 0x00, 0x01, 0x00, 0x01, 0x67, 0x01,
        0x08, 0x00, 0x02, 0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x01, 0x06, 0x00,
        0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01,
        0x69, 0x01, 0x06, 0x03, 0x01, 0x00, 0x02, 0x66, 0x74};

    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Wasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    EXPECT_FALSE(V.validate(*Comp));
  }
}

// A value definition whose type transitively contains a handle is rejected
// even when its payload carries none.
TEST(ComponentValidatorTest, EndToEndValueHandleTypeRejected) {
  // wasm-tools cannot emit value sections: the components are encoded by hand.
  // (component
  //   (type $s (stream u8))
  //   (type $t (option $s))
  //   (value $v $t none)
  //   (export "v" (value $v)))
  std::array<WasmEdge::Byte, 31> StreamInOptionWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x06, 0x02,
      0x66, 0x01, 0x7d, 0x6b, 0x00, 0x0c, 0x04, 0x01, 0x01, 0x01, 0x00,
      0x0b, 0x07, 0x01, 0x00, 0x01, 0x76, 0x02, 0x00, 0x00};
  {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(StreamInOptionWasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueContainsHandle);
  }

  // (component
  //   (type $t (option error-context))
  //   (value $v $t none)
  //   (export "v" (value $v)))
  std::array<WasmEdge::Byte, 28> ErrorContextInOptionWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x03,
      0x01, 0x6b, 0x64, 0x0c, 0x04, 0x01, 0x00, 0x01, 0x00, 0x0b,
      0x07, 0x01, 0x00, 0x01, 0x76, 0x02, 0x00, 0x00};
  {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(ErrorContextInOptionWasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueContainsHandle);
  }

  // (component
  //   (value $v error-context <empty payload>)
  //   (export "v" (value $v)))
  std::array<WasmEdge::Byte, 22> ErrorContextWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0c, 0x03, 0x01,
      0x64, 0x00, 0x0b, 0x07, 0x01, 0x00, 0x01, 0x76, 0x02, 0x00, 0x00};
  Loader::Loader Loader(Conf);
  auto Unit = Loader.parseWasmUnit(ErrorContextWasm);
  ASSERT_TRUE(Unit);
  auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
  Validator::Validator V(Conf);
  auto Res = V.validate(*Comp);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueContainsHandle);
}

// The result of task.return cannot transitively contain a borrow.
TEST(ComponentValidatorTest, EndToEndTaskReturnBorrowRejected) {
  // (component
  //   (type $r (resource (rep i32)))
  //   (core func (canon task.return (result (borrow $r)))))
  std::array<WasmEdge::Byte, 23> BorrowWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x06, 0x02, 0x3f,
      0x7f, 0x00, 0x68, 0x00, 0x08, 0x05, 0x01, 0x09, 0x00, 0x01, 0x00};
  {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(BorrowWasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentTaskReturnContainsBorrow);
  }

  // (component
  //   (type $r (resource (rep i32)))
  //   (type $t (tuple u32 (borrow $r)))
  //   (core func (canon task.return (result $t))))
  std::array<WasmEdge::Byte, 27> BorrowInTupleWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07,
      0x0a, 0x03, 0x3f, 0x7f, 0x00, 0x68, 0x00, 0x6f, 0x02,
      0x79, 0x01, 0x08, 0x05, 0x01, 0x09, 0x00, 0x02, 0x00};
  {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(BorrowInTupleWasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentTaskReturnContainsBorrow);
  }

  // (component
  //   (type $r (resource (rep i32)))
  //   (core func (canon task.return (result (own $r)))))
  std::array<WasmEdge::Byte, 23> OwnWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x06, 0x02, 0x3f,
      0x7f, 0x00, 0x69, 0x00, 0x08, 0x05, 0x01, 0x09, 0x00, 0x01, 0x00};
  Loader::Loader Loader(Conf);
  auto Unit = Loader.parseWasmUnit(OwnWasm);
  ASSERT_TRUE(Unit);
  auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
  Validator::Validator V(Conf);
  EXPECT_TRUE(V.validate(*Comp));
}

// The table of thread.new-indirect must be exactly `funcref`.
TEST(ComponentValidatorTest, EndToEndThreadNewIndirectTableType) {
  // (component
  //   (core type $start (func (param i32)))
  //   (core module $m (table (export "t") 1 funcref))
  //   (core instance $i (instantiate $m))
  //   (alias core export $i "t" (core table $t))
  //   (core func (canon thread.new-indirect $start (core table $t))))
  std::array<WasmEdge::Byte, 59> FuncRefWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x05, 0x01, 0x60,
      0x01, 0x7f, 0x00, 0x01, 0x15, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x05, 0x01, 0x01, 0x74,
      0x01, 0x00, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x07, 0x01, 0x00,
      0x01, 0x01, 0x00, 0x01, 0x74, 0x08, 0x04, 0x01, 0x27, 0x00, 0x00};
  {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(FuncRefWasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(*Comp));
  }

  // The same with a table of the non-nullable `(ref func)`.
  // (component
  //   (core type $start (func (param i32)))
  //   (core module $m
  //     (func $f)
  //     (table (export "t") 1 (ref func) (ref.func $f)))
  //   (core instance $i (instantiate $m))
  //   (alias core export $i "t" (core table $t))
  //   (core func (canon thread.new-indirect $start (core table $t))))
  std::array<WasmEdge::Byte, 81> NonNullFuncRefWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x05, 0x01, 0x60,
      0x01, 0x7f, 0x00, 0x01, 0x2b, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
      0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04,
      0x0a, 0x01, 0x40, 0x00, 0x64, 0x70, 0x00, 0x01, 0xd2, 0x00, 0x0b, 0x07,
      0x05, 0x01, 0x01, 0x74, 0x01, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b,
      0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x07, 0x01, 0x00, 0x01, 0x01,
      0x00, 0x01, 0x74, 0x08, 0x04, 0x01, 0x27, 0x00, 0x00};
  Loader::Loader Loader(Conf);
  auto Unit = Loader.parseWasmUnit(NonNullFuncRefWasm);
  ASSERT_TRUE(Unit);
  auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
  Validator::Validator V(Conf);
  auto Res = V.validate(*Comp);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::ComponentThreadTableType);
}

// Core instance extern checking where the instantiated module is an imported
// core module type rather than an inline module.

// Builds a component that links two imported core modules by type:
//   (core type (module (export "g" <ExpDesc>)))      ;; core:type 0 (provider)
//   (core type (module (import "provider" "g" <ImpDesc>)))  ;; core:type 1
//   (import "provider-mod" (core module (type 0)))    ;; core:module 0
//   (import "consumer-mod" (core module (type 1)))    ;; core:module 1
//   (core instance (instantiate 0))                   ;; core instance 0
//   (core instance (instantiate 1 (with "provider" (instance 0))))
// so the provider's exported core extern is subtype-checked against the
// consumer's import on instantiation.
AST::Component::Component
buildCoreModuleLinkComponent(AST::Component::CoreImportDesc ExpDesc,
                             AST::Component::CoreImportDesc ImpDesc) {
  AST::Component::Component Comp;

  // CoreTypeSection with the two module types.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
  auto &CoreTypeSec =
      std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

  // core:type 0 (provider): (module (export "g" <ExpDesc>))
  std::vector<AST::Component::CoreModuleDecl> Decls0;
  AST::Component::CoreExportDecl CExp;
  CExp.getName() = "g";
  CExp.getImportDesc() = std::move(ExpDesc);
  AST::Component::CoreModuleDecl DE;
  DE.setExport(std::move(CExp));
  Decls0.push_back(std::move(DE));
  CoreTypeSec.getContent().emplace_back();
  CoreTypeSec.getContent().back().setModuleType(std::move(Decls0));

  // core:type 1 (consumer): (module (import "provider" "g" <ImpDesc>))
  std::vector<AST::Component::CoreModuleDecl> Decls1;
  AST::Component::CoreImportDecl CImp;
  CImp.getModuleName() = "provider";
  CImp.getName() = "g";
  CImp.getImportDesc() = std::move(ImpDesc);
  AST::Component::CoreModuleDecl DI;
  DI.setImport(std::move(CImp));
  Decls1.push_back(std::move(DI));
  CoreTypeSec.getContent().emplace_back();
  CoreTypeSec.getContent().back().setModuleType(std::move(Decls1));

  // ImportSection: import the two core modules ascribed to those types.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::ImportSection>();
  auto &ImpSec =
      std::get<AST::Component::ImportSection>(Comp.getSections().back());
  ImpSec.getContent().emplace_back();
  ImpSec.getContent().back().getName() = "provider-mod";
  ImpSec.getContent().back().getDesc().setCoreTypeIdx(0);
  ImpSec.getContent().emplace_back();
  ImpSec.getContent().back().getName() = "consumer-mod";
  ImpSec.getContent().back().getDesc().setCoreTypeIdx(1);

  // CoreInstanceSection: instantiate provider then consumer.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::CoreInstanceSection>();
  auto &CoreInstSec =
      std::get<AST::Component::CoreInstanceSection>(Comp.getSections().back());
  // Core instance 0: instantiate core module 0 (provider), no args.
  CoreInstSec.getContent().emplace_back();
  CoreInstSec.getContent().back().setInstantiateArgs(
      0U, AST::Component::CoreInstance::InstantiateArgs{});
  // Core instance 1: instantiate core module 1 (consumer) with the provider.
  AST::Component::InstantiateArg<uint32_t> Arg;
  Arg.getName() = "provider";
  Arg.getIndex() = 0U;
  CoreInstSec.getContent().emplace_back();
  CoreInstSec.getContent().back().setInstantiateArgs(1U, {Arg});
  return Comp;
}

// Helper: build a CoreImportDesc carrying a global type.
AST::Component::CoreImportDesc mkGlobalDesc(ValType VT, ValMut Mut) {
  AST::Component::CoreImportDesc D;
  D.setGlobalType(AST::GlobalType(VT, Mut));
  return D;
}

// Helper: build a CoreImportDesc carrying a table type.
AST::Component::CoreImportDesc mkTableDesc(ValType RefT, uint64_t Min) {
  AST::Component::CoreImportDesc D;
  D.setTableType(AST::TableType(RefT, Min));
  return D;
}

// Helper: build a CoreImportDesc carrying a memory type.
AST::Component::CoreImportDesc mkMemoryDesc(const AST::Limit &L) {
  AST::Component::CoreImportDesc D;
  D.setMemoryType(AST::MemoryType(L));
  return D;
}

TEST(ComponentValidatorTest, CoreImportTypeMatch) {
  // Test matching the types of core imports.
  //
  //   1.  Core import memory32 rejects memory64.
  //   2.  Core import memory32 accepts memory32.
  //   3.  Core import global type mismatch.
  //   4.  Core import global mutability mismatch.
  //   5.  Core import global type match.
  //   6.  Core import table elem type mismatch.
  //   7.  Core import table limits mismatch.
  //   8.  Core import table type match.
  //   9.  Core import memory64 rejects memory32.

  {
    // Provide a 64-bit memory where a 32-bit memory is imported -> reject.
    auto Comp = buildMemoryLinkComponent(AST::MemoryType(AST::Limit(1, true)));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Provide a 32-bit memory matching the 32-bit import -> accept.
    auto Comp = buildMemoryLinkComponent(AST::MemoryType(AST::Limit(1)));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // Provider exports (global (mut i64)); consumer imports (global (mut i32)).
    auto Comp =
        buildCoreModuleLinkComponent(mkGlobalDesc(TypeCode::I64, ValMut::Var),
                                     mkGlobalDesc(TypeCode::I32, ValMut::Var));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Same value type but mutability differs (var vs const) -> reject.
    auto Comp =
        buildCoreModuleLinkComponent(mkGlobalDesc(TypeCode::I32, ValMut::Const),
                                     mkGlobalDesc(TypeCode::I32, ValMut::Var));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Provider and consumer agree on (global (mut i64)) -> accept.
    auto Comp =
        buildCoreModuleLinkComponent(mkGlobalDesc(TypeCode::I64, ValMut::Var),
                                     mkGlobalDesc(TypeCode::I64, ValMut::Var));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // Provider exports a funcref table; consumer imports an externref table.
    auto Comp = buildCoreModuleLinkComponent(
        mkTableDesc(TypeCode::FuncRef, 1), mkTableDesc(TypeCode::ExternRef, 1));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Consumer requires min 5; provider only offers min 1 -> reject.
    auto Comp = buildCoreModuleLinkComponent(mkTableDesc(TypeCode::FuncRef, 1),
                                             mkTableDesc(TypeCode::FuncRef, 5));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // Provider offers min 5 where consumer requires min 1 -> accept.
    auto Comp = buildCoreModuleLinkComponent(mkTableDesc(TypeCode::FuncRef, 5),
                                             mkTableDesc(TypeCode::FuncRef, 1));
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // Provider exports a 32-bit memory; consumer imports a 64-bit memory.
    auto Comp = buildCoreModuleLinkComponent(mkMemoryDesc(AST::Limit(1)),
                                             mkMemoryDesc(AST::Limit(1, true)));
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, ValueConsumption) {
  // Test the consumption of values.
  //
  //   1.  Value not consumed at end of component.
  //   2.  Value consumed exactly once by export.
  //   3.  Export consumes same value twice.
  //   4.  Value consumed exactly once by start.
  //   5.  Start consumes same value twice.
  //   6.  Start argument value index out of bounds.

  {
    // Import a value, never consume it -> reject
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "val0";
    ImpSec.getContent().back().getDesc().setValueBound(
        ComponentValType(ComponentTypeCode::U32));

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueNotConsumed);
  }

  {
    // Import a value, export it once -> accept
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "val0";
    ImpSec.getContent().back().getDesc().setValueBound(
        ComponentValType(ComponentTypeCode::U32));

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ExportSection>();
    auto &ExpSec =
        std::get<AST::Component::ExportSection>(Comp.getSections().back());
    ExpSec.getContent().emplace_back();
    ExpSec.getContent().back().getName() = "exp0";
    ExpSec.getContent().back().getSortIndex().getSort().setIsCore(false);
    ExpSec.getContent().back().getSortIndex().getSort().setSortType(
        AST::Component::Sort::SortType::Value);
    ExpSec.getContent().back().getSortIndex().setIdx(0);

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_TRUE(Res);
  }

  {
    // Import a value, export it twice -> reject
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "val0";
    ImpSec.getContent().back().getDesc().setValueBound(
        ComponentValType(ComponentTypeCode::U32));

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ExportSection>();
    auto &ExpSec =
        std::get<AST::Component::ExportSection>(Comp.getSections().back());

    ExpSec.getContent().emplace_back();
    ExpSec.getContent().back().getName() = "exp0";
    ExpSec.getContent().back().getSortIndex().getSort().setIsCore(false);
    ExpSec.getContent().back().getSortIndex().getSort().setSortType(
        AST::Component::Sort::SortType::Value);
    ExpSec.getContent().back().getSortIndex().setIdx(0);

    ExpSec.getContent().emplace_back();
    ExpSec.getContent().back().getName() = "exp1";
    ExpSec.getContent().back().getSortIndex().getSort().setIsCore(false);
    ExpSec.getContent().back().getSortIndex().getSort().setSortType(
        AST::Component::Sort::SortType::Value);
    ExpSec.getContent().back().getSortIndex().setIdx(0);

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueAlreadyConsumed);
  }

  {
    // Import a value, call a start function with that value -> accept
    AST::Component::Component Comp;

    // 1. Define a function type (param: u32, result: none)
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec.getContent().emplace_back();
    AST::Component::FuncType FT;
    FT.setParamList({AST::Component::LabelValType(
        "arg0"s, ComponentValType(ComponentTypeCode::U32))});
    TypeSec.getContent().back().setFuncType(std::move(FT));

    // 2. Import section: first import the value, then the function using type 0
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());

    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "val0";
    ImpSec.getContent().back().getDesc().setValueBound(
        ComponentValType(ComponentTypeCode::U32));

    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "func0";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    // 3. Start section calling func0 (funcidx 0) with val0 (valueidx 0)
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::StartSection>();
    auto &StartSec =
        std::get<AST::Component::StartSection>(Comp.getSections().back());
    StartSec.getContent().getFunctionIndex() = 0;
    StartSec.getContent().getArguments() = {0};
    StartSec.getContent().getResult() = 0;

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_TRUE(Res);
  }

  {
    // Import a value, pass it twice to a start function -> reject
    AST::Component::Component Comp;

    // 1. Define a function type (param: u32, u32, result: none)
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec.getContent().emplace_back();
    AST::Component::FuncType FT;
    FT.setParamList({AST::Component::LabelValType(
                         "arg0"s, ComponentValType(ComponentTypeCode::U32)),
                     AST::Component::LabelValType(
                         "arg1"s, ComponentValType(ComponentTypeCode::U32))});
    TypeSec.getContent().back().setFuncType(std::move(FT));

    // 2. Import section: first import the value, then the function using type 0
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());

    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "val0";
    ImpSec.getContent().back().getDesc().setValueBound(
        ComponentValType(ComponentTypeCode::U32));

    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "func0";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    // 3. Start section calling func0 (funcidx 0) with args {0, 0}
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::StartSection>();
    auto &StartSec =
        std::get<AST::Component::StartSection>(Comp.getSections().back());
    StartSec.getContent().getFunctionIndex() = 0;
    StartSec.getContent().getArguments() = {0, 0};
    StartSec.getContent().getResult() = 0;

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueAlreadyConsumed);
  }

  {
    // Call a start function whose argument references a value index that does
    // not exist in the empty value index space: reject with
    // ComponentInvalidIndex.
    AST::Component::Component Comp;

    // 1. Define a function type (param: u32, result: none).
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());
    TypeSec.getContent().emplace_back();
    AST::Component::FuncType FT;
    FT.setParamList({AST::Component::LabelValType(
        "arg0"s, ComponentValType(ComponentTypeCode::U32))});
    TypeSec.getContent().back().setFuncType(std::move(FT));

    // 2. Import only the function (no value is imported, so the value index
    // space stays empty).
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ImportSection>();
    auto &ImpSec =
        std::get<AST::Component::ImportSection>(Comp.getSections().back());
    ImpSec.getContent().emplace_back();
    ImpSec.getContent().back().getName() = "func0";
    ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

    // 3. Start section calling func0 with value index 0, which is out of
    //    bounds.
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::StartSection>();
    auto &StartSec =
        std::get<AST::Component::StartSection>(Comp.getSections().back());
    StartSec.getContent().getFunctionIndex() = 0;
    StartSec.getContent().getArguments() = {0};
    StartSec.getContent().getResult() = 0;

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentInvalidIndex);
  }
}

// Async canonical option rules

// Helper: build a Component whose core func 0 has the callback signature
// [i32 i32 i32] -> [i32], lowered from a three-u32-param func.
inline AST::Component::Component makeCompWithCallbackShapedCoreFunc() {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  AST::Component::FuncType FT;
  std::vector<AST::Component::LabelValType> Params;
  Params.emplace_back("a", ComponentValType(ComponentTypeCode::U32));
  Params.emplace_back("b", ComponentValType(ComponentTypeCode::U32));
  Params.emplace_back("c", ComponentValType(ComponentTypeCode::U32));
  FT.setParamList(std::move(Params));
  FT.setResult(ComponentValType(ComponentTypeCode::U32));
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setFuncType(std::move(FT));

  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::ImportSection>();
  auto &ImpSec =
      std::get<AST::Component::ImportSection>(Comp.getSections().back());
  ImpSec.getContent().emplace_back();
  ImpSec.getContent().back().getName() = "f";
  ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

  auto &CanonSec = appendCanonSection(Comp);
  AST::Component::Canonical Lower;
  Lower.setOpCode(ComponentCanonOpCode::Lower);
  Lower.setIndex(0);
  CanonSec.getContent().emplace_back(std::move(Lower));
  return Comp;
}

TEST(ComponentValidatorTest, CanonAsyncOptions) {
  // Test the async options of canon functions.
  //
  //   1.  Lower callback rejected by site rule.
  //   2.  Lower duplicate async rejected.
  //   3.  Lift duplicate callback rejected.
  //   4.  Lift callback without async rejected.

  {
    // `callback` is only allowed on `canon lift`, so the site rule must fire
    // before the core function index is even resolved.
    auto Comp = makeCompWithImportedFunc();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lower);
    C.setIndex(0);
    C.setOptions({mkOpt(ComponentCanonOptCode::Async),
                  mkOpt(ComponentCanonOptCode::Callback, 0)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonCallbackOnLower);
  }

  // Lower duplicate async rejected.
  {
    auto Comp = makeCompWithImportedFunc();
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lower);
    C.setIndex(0);
    C.setOptions({mkOpt(ComponentCanonOptCode::Async),
                  mkOpt(ComponentCanonOptCode::Async)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonAsyncDuplicated);
  }

  // Lift duplicate callback rejected.
  {
    auto Comp = makeCompWithCallbackShapedCoreFunc();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lift);
    C.setIndex(0);       // core func 0
    C.setTargetIndex(0); // functype 0
    C.setOptions({mkOpt(ComponentCanonOptCode::Async),
                  mkOpt(ComponentCanonOptCode::Callback, 0),
                  mkOpt(ComponentCanonOptCode::Callback, 0)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonCallbackDuplicated);
  }

  // Lift callback without async rejected.
  {
    auto Comp = makeCompWithCallbackShapedCoreFunc();
    auto &CanonSec =
        std::get<AST::Component::CanonSection>(Comp.getSections().back());
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Lift);
    C.setIndex(0);
    C.setTargetIndex(0);
    C.setOptions({mkOpt(ComponentCanonOptCode::Callback, 0)});
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonCallbackRequiresAsync);
  }
}

// context.get / context.set slot immediate

// Helper: append a `context.get`/`context.set` naming the given slot and type.
// The loader stores the slot immediate as the constant value.
inline AST::Component::Component
makeCompWithContextSlot(ComponentCanonOpCode C, uint32_t Slot,
                        ValType Ty = ValType(TypeCode::I32)) {
  AST::Component::Component Comp;
  auto &CanonSec = appendCanonSection(Comp);
  AST::Component::Canonical Canon;
  Canon.setOpCode(C);
  Canon.setConstVal(Slot);
  Canon.setContextType(Ty);
  CanonSec.getContent().emplace_back(std::move(Canon));
  return Comp;
}

// Helper: append two context built-ins, so the shared-type rule can be
// exercised across a whole component.
inline AST::Component::Component makeCompWithTwoContexts(ValType First,
                                                         ValType Second) {
  AST::Component::Component Comp;
  auto &CanonSec = appendCanonSection(Comp);
  for (const auto &[Code, Ty] :
       {std::pair{ComponentCanonOpCode::Context__get, First},
        std::pair{ComponentCanonOpCode::Context__set, Second}}) {
    AST::Component::Canonical Canon;
    Canon.setOpCode(Code);
    Canon.setConstVal(0);
    Canon.setContextType(Ty);
    CanonSec.getContent().emplace_back(std::move(Canon));
  }
  return Comp;
}

TEST(ComponentValidatorTest, CanonContextSlot) {
  // Test the slots of canon context.get and context.set.
  //
  //   1.  Get slot in bounds passes.
  //   2.  Get slot out of bounds fails.
  //   3.  Set slot out of bounds fails.
  //   4.  Get I64 type passes.
  //   5.  Get I64 needs memory64.
  //   6.  Set non integer type fails.
  //   7.  Same type twice passes.
  //   8.  Mixed types fail.

  // Get slot in bounds passes.
  {
    auto Comp = makeCompWithContextSlot(ComponentCanonOpCode::Context__get, 1);
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(Comp));
  }

  // Get slot out of bounds fails.
  {
    auto Comp = makeCompWithContextSlot(ComponentCanonOpCode::Context__get, 7);
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentContextSlotOutOfBounds);
  }

  // Set slot out of bounds fails.
  {
    auto Comp = makeCompWithContextSlot(ComponentCanonOpCode::Context__set, 2);
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentContextSlotOutOfBounds);
  }

  // Get I64 type passes.
  {
    auto Comp = makeCompWithContextSlot(ComponentCanonOpCode::Context__get, 0,
                                        ValType(TypeCode::I64));
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(Comp));
  }

  {
    // A 64-bit slot is gated like a 64-bit resource rep. The default Configure
    // enables Memory64, so this one has to turn it off explicitly.
    Configure NoMemory64;
    NoMemory64.addProposal(Proposal::Component);
    NoMemory64.removeProposal(Proposal::Memory64);
    auto Comp = makeCompWithContextSlot(ComponentCanonOpCode::Context__get, 0,
                                        ValType(TypeCode::I64));
    Validator::Validator V(NoMemory64);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentContextTypeInvalid);
  }

  // Set non integer type fails.
  {
    auto Comp = makeCompWithContextSlot(ComponentCanonOpCode::Context__set, 0,
                                        ValType(TypeCode::F32));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentContextTypeInvalid);
  }

  // Same type twice passes.
  {
    auto Comp =
        makeCompWithTwoContexts(ValType(TypeCode::I64), ValType(TypeCode::I64));
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(Comp));
  }

  // Mixed types fail.
  {
    auto Comp =
        makeCompWithTwoContexts(ValType(TypeCode::I32), ValType(TypeCode::I64));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentContextTypeMismatch);
  }
}

// Import and export name attributes

// Helper: import a func named "f" carrying the given `external-id` values.
inline AST::Component::Component
makeCompWithExternalIds(std::vector<std::string> Ids) {
  auto Comp = makeCompWithImportedFunc();
  auto &ImpSec =
      std::get<AST::Component::ImportSection>(Comp.getSections().back());
  ImpSec.getContent().back().getExternalIds() = std::move(Ids);
  return Comp;
}

TEST(ComponentValidatorTest, ImportSingleExternalIdPasses) {
  auto Comp = makeCompWithExternalIds({"the-id"});
  Validator::Validator V(Conf);
  EXPECT_TRUE(V.validate(Comp));
}

// Helper: import an empty instance under the given name, carrying the given
// `version-suffix` values.
inline AST::Component::Component
makeCompWithVersionSuffix(std::string Name, std::vector<std::string> Suffixes) {
  AST::Component::Component Comp;
  // Need an InstanceType at type index 0.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setInstanceType(AST::Component::InstanceType());
  // Import an instance of that type.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::ImportSection>();
  auto &ImpSec =
      std::get<AST::Component::ImportSection>(Comp.getSections().back());
  ImpSec.getContent().emplace_back();
  ImpSec.getContent().back().getName() = std::move(Name);
  ImpSec.getContent().back().getDesc().setInstanceTypeIdx(0);
  ImpSec.getContent().back().getVersionSuffixes() = std::move(Suffixes);
  return Comp;
}

TEST(ComponentValidatorTest, VersionSuffix) {
  // Test version suffixes.
  //
  //   1.  Restores canon version.
  //   2.  Must form semver.
  //   3.  Needs canon version.
  //   4.  Needs interface name.
  //   5.  Needs interface version.
  //   6.  Canon version needs version suffix.

  {
    // `@1` is the canonical version the suffix puts back: 1 ++ .2.3 = 1.2.3.
    auto Comp = makeCompWithVersionSuffix("a:b/c@1", {".2.3"});
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(Comp));
  }

  {
    // 1 ++ -alpha is not a semver, because the minor and patch are missing.
    auto Comp = makeCompWithVersionSuffix("a:b/c@1", {"-alpha"});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentNameUnexpectedCharacter);
  }

  {
    // 1.0.0-alpha has a pre-release, so its canonical version is itself.
    auto Comp = makeCompWithVersionSuffix("a:b/c@1.0.0", {"-alpha"});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentVersionSuffixNotCanonical);
  }

  // Needs interface name.
  {
    auto Comp = makeCompWithVersionSuffix("f", {".2.3"});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentVersionSuffixName);
  }

  // Needs interface version.
  {
    auto Comp = makeCompWithVersionSuffix("a:b/c", {".2.3"});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentVersionSuffixNoVersion);
  }

  {
    // `@1` alone is not a semver.
    auto Comp = makeCompWithVersionSuffix("a:b/c@1", {});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentNameUnexpectedEnd);
  }
}

// borrow inside a stream or future element type

// Helper: a resource at type 0, a handle to it at type 1, optionally a list of
// it at type 2, and the last one wrapped in a stream or a future.
inline AST::Component::Component
makeCompWithAsyncElem(bool IsFuture, bool ElemIsBorrow, bool ThroughList) {
  auto Comp = makeCompWithLocalResource();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  // Type 1: (borrow 0) or (own 0).
  TypeSec.getContent().emplace_back();
  AST::Component::DefValType Handle;
  if (ElemIsBorrow) {
    Handle.setBorrow(AST::Component::BorrowTy{0});
  } else {
    Handle.setOwn(AST::Component::OwnTy{0});
  }
  TypeSec.getContent().back().setDefValType(std::move(Handle));
  uint32_t Elem = 1;
  if (ThroughList) {
    // Type 2: (list 1).
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType List;
    List.setList(AST::Component::ListTy{ComponentValType(1), std::nullopt});
    TypeSec.getContent().back().setDefValType(std::move(List));
    Elem = 2;
  }
  TypeSec.getContent().emplace_back();
  AST::Component::DefValType Async;
  if (IsFuture) {
    Async.setFuture(AST::Component::FutureTy{ComponentValType(Elem)});
  } else {
    Async.setStream(AST::Component::StreamTy{ComponentValType(Elem)});
  }
  TypeSec.getContent().back().setDefValType(std::move(Async));
  return Comp;
}

TEST(ComponentValidatorTest, StreamFutureElemBorrow) {
  // Test borrows in stream and future elements.
  //
  //   1.  Future of borrow rejected.
  //   2.  Stream of borrow rejected.
  //   3.  Future of list of borrow rejected.
  //   4.  Future of own passes.

  // Future of borrow rejected.
  {
    auto Comp = makeCompWithAsyncElem(true, true, false);
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentStreamFutureContainsBorrow);
  }

  // Stream of borrow rejected.
  {
    auto Comp = makeCompWithAsyncElem(false, true, false);
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentStreamFutureContainsBorrow);
  }

  {
    // The rule is transitive, so a borrow reached through a list still counts.
    auto Comp = makeCompWithAsyncElem(true, true, true);
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentStreamFutureContainsBorrow);
  }

  // Future of own passes.
  {
    auto Comp = makeCompWithAsyncElem(true, false, false);
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, StreamFutureBuiltinType) {
  // Test the types of the stream and future built-ins.
  //
  //   1.  A stream built-in on a future type.
  //   2.  A future built-in on a stream type.

  // A stream built-in on a future type.
  {
    auto Comp = makeCompWithAsyncElem(true, false, false);
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Stream__drop_readable);
    C.setIndex(2);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentStreamTypeRequired);
  }

  // A future built-in on a stream type.
  {
    auto Comp = makeCompWithAsyncElem(false, false, false);
    auto &CanonSec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Future__drop_readable);
    C.setIndex(2);
    CanonSec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentFutureTypeRequired);
  }
}

// Canonical ABI element size limit

// Helper: a component defining `(list u64 Len)`.
inline AST::Component::Component makeCompWithFixedU64List(uint32_t Len) {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  TypeSec.getContent().emplace_back();
  AST::Component::DefValType List;
  List.setList(
      AST::Component::ListTy{ComponentValType(ComponentTypeCode::U64), Len});
  TypeSec.getContent().back().setDefValType(std::move(List));
  return Comp;
}

TEST(ComponentValidatorTest, ElemSizeLimit) {
  // Test the element size limit.
  //
  //   1.  Elem size below limit passes.
  //   2.  Elem size at limit fails.
  //   3.  Elem size borrow counts eight bytes.

  {
    // 2^25 - 1 elements of 8 bytes stay below 2^28 bytes.
    auto Comp = makeCompWithFixedU64List((1U << 25) - 1U);
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(Comp));
  }

  {
    // 2^25 elements of 8 bytes reach 2^28 bytes.
    auto Comp = makeCompWithFixedU64List(1U << 25);
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueSizeTooLarge);
  }

  // A borrow is sized as the widest representation a resource can have, so a
  // fixed-length list of 2^25 borrows reaches the element size limit.
  {
    // (component
    //   (type $r (resource (rep i32)))
    //   (type (list (borrow $r) 33554432)))
    std::array<WasmEdge::Byte, 46> AtLimitWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0c, 0x03, 0x3f,
        0x7f, 0x00, 0x68, 0x00, 0x67, 0x01, 0x80, 0x80, 0x80, 0x10, 0x00, 0x16,
        0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
        0x61, 0x6d, 0x65, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x72};
    // The same list with one element fewer.
    // (component
    //   (type $r (resource (rep i32)))
    //   (type (list (borrow $r) 33554431)))
    std::array<WasmEdge::Byte, 46> BelowLimitWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0c, 0x03, 0x3f,
        0x7f, 0x00, 0x68, 0x00, 0x67, 0x01, 0xff, 0xff, 0xff, 0x0f, 0x00, 0x16,
        0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
        0x61, 0x6d, 0x65, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x72};
    auto Validate = [](Span<const Byte> Wasm) -> Expect<void> {
      Loader::Loader Loader(Conf);
      EXPECTED_TRY(auto Unit, Loader.parseWasmUnit(Wasm));
      Validator::Validator V(Conf);
      return V.validate(
          *std::get<std::unique_ptr<AST::Component::Component>>(Unit));
    };
    auto Res = Validate(AtLimitWasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentValueSizeTooLarge);
    EXPECT_TRUE(Validate(BelowLimitWasm));
  }
}

// Value payload decoding

// Helper: decode a `val(t)` payload for a primitive type. No type index can
// appear in these payloads, so an empty scope resolves none.
inline Expect<ComponentValVariant> decodePrimValue(std::vector<Byte> Data,
                                                   ComponentTypeCode Code) {
  const Validator::Component::Scope Empty(
      Validator::Component::ScopeKind::Component, nullptr);
  Validator::Component::ValueDecoder Dec(
      Span<const Byte>(Data.data(), Data.size()), Empty);
  return Dec.decode(ComponentValType(Code));
}

// Helper: a component that defines and exports one value type, and exports a
// value of that type with the given payload.
inline AST::Component::Component
makeCompWithValue(AST::Component::DefValType Type, std::vector<Byte> Data) {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setDefValType(std::move(Type));

  // The export gives the type the index 1, which exports may refer to.
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::ExportSection>();
  auto &TypeExpSec =
      std::get<AST::Component::ExportSection>(Comp.getSections().back());
  TypeExpSec.getContent().emplace_back();
  TypeExpSec.getContent().back().getName() = "t";
  TypeExpSec.getContent().back().getSortIndex().getSort().setIsCore(false);
  TypeExpSec.getContent().back().getSortIndex().getSort().setSortType(
      AST::Component::Sort::SortType::Type);
  TypeExpSec.getContent().back().getSortIndex().setIdx(0);

  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::ValueSection>();
  auto &ValSec =
      std::get<AST::Component::ValueSection>(Comp.getSections().back());
  ValSec.getContent().emplace_back();
  ValSec.getContent().back().getType() = ComponentValType(1U);
  ValSec.getContent().back().getData() = std::move(Data);

  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::ExportSection>();
  auto &ExpSec =
      std::get<AST::Component::ExportSection>(Comp.getSections().back());
  ExpSec.getContent().emplace_back();
  ExpSec.getContent().back().getName() = "exp0";
  ExpSec.getContent().back().getSortIndex().getSort().setIsCore(false);
  ExpSec.getContent().back().getSortIndex().getSort().setSortType(
      AST::Component::Sort::SortType::Value);
  ExpSec.getContent().back().getSortIndex().setIdx(0);
  return Comp;
}

TEST(ComponentValidatorTest, ValueDecode) {
  // Test decoding values.
  //
  //   1.  Signed LEB range.
  //   2.  Char rejects overlong.
  //   3.  String requires utf8.
  //   4.  The other primitive types.
  //   5.  Records and tuples.
  //   6.  Variants and enums.
  //   7.  Lists and maps.
  //   8.  Flags.
  //   9.  Options and results.

  {
    // The extremes of `s16` round-trip.
    auto Min = decodePrimValue({0x80, 0x80, 0x7E}, ComponentTypeCode::S16);
    ASSERT_TRUE(Min);
    EXPECT_EQ(std::get<int16_t>(*Min), INT16_MIN);
    auto Max = decodePrimValue({0xFF, 0xFF, 0x01}, ComponentTypeCode::S16);
    ASSERT_TRUE(Max);
    EXPECT_EQ(std::get<int16_t>(*Max), INT16_MAX);
    // Out-of-range encodings are malformed instead of being truncated: this
    // sequence decodes to -1048576, which truncates to 0 in `int16_t`.
    EXPECT_FALSE(decodePrimValue({0x80, 0x80, 0x40}, ComponentTypeCode::S16));
    // 32768 does not fit `s16` either.
    EXPECT_FALSE(decodePrimValue({0x80, 0x80, 0x02}, ComponentTypeCode::S16));
    // Too many bytes for the declared width.
    EXPECT_FALSE(
        decodePrimValue({0x80, 0x80, 0x80, 0x00}, ComponentTypeCode::S16));
    // The same rules hold for `s32`.
    auto S32 =
        decodePrimValue({0xFF, 0xFF, 0xFF, 0xFF, 0x07}, ComponentTypeCode::S32);
    ASSERT_TRUE(S32);
    EXPECT_EQ(std::get<int32_t>(*S32), INT32_MAX);
    EXPECT_FALSE(decodePrimValue({0x80, 0x80, 0x80, 0x80, 0x40},
                                 ComponentTypeCode::S32));
  }

  // Char rejects overlong.
  {
    auto Ok = decodePrimValue({0xC2, 0x80}, ComponentTypeCode::Char);
    ASSERT_TRUE(Ok);
    EXPECT_EQ(std::get<uint32_t>(*Ok), UINT32_C(0x80));
    // U+0000 encoded in two bytes, U+0000 in three, and U+0800 in four.
    EXPECT_FALSE(decodePrimValue({0xC0, 0x80}, ComponentTypeCode::Char));
    EXPECT_FALSE(decodePrimValue({0xE0, 0x80, 0x80}, ComponentTypeCode::Char));
    EXPECT_FALSE(
        decodePrimValue({0xF0, 0x80, 0xA0, 0x80}, ComponentTypeCode::Char));
    // Surrogates and out-of-range scalars stay rejected.
    EXPECT_FALSE(decodePrimValue({0xED, 0xA0, 0x80}, ComponentTypeCode::Char));
    EXPECT_FALSE(
        decodePrimValue({0xF7, 0xBF, 0xBF, 0xBF}, ComponentTypeCode::Char));
  }

  // String requires utf8.
  {
    auto Ok =
        decodePrimValue({0x03, 0x61, 0xC2, 0x80}, ComponentTypeCode::String);
    ASSERT_TRUE(Ok);
    EXPECT_EQ(std::get<std::string>(*Ok), "a\xC2\x80"s);
    // A lone continuation byte, an overlong sequence, and a sequence truncated
    // by the declared length are all malformed.
    EXPECT_FALSE(decodePrimValue({0x01, 0x80}, ComponentTypeCode::String));
    EXPECT_FALSE(
        decodePrimValue({0x02, 0xC0, 0x80}, ComponentTypeCode::String));
    EXPECT_FALSE(
        decodePrimValue({0x01, 0xC2, 0x80}, ComponentTypeCode::String));
  }

  // The other primitive types.
  {
    auto True = decodePrimValue({0x01}, ComponentTypeCode::Bool);
    ASSERT_TRUE(True);
    EXPECT_TRUE(std::get<bool>(*True));
    EXPECT_FALSE(decodePrimValue({0x02}, ComponentTypeCode::Bool));
    EXPECT_FALSE(decodePrimValue({0x01, 0x00}, ComponentTypeCode::Bool));
    auto U8 = decodePrimValue({0xFF}, ComponentTypeCode::U8);
    ASSERT_TRUE(U8);
    EXPECT_EQ(std::get<uint8_t>(*U8), UINT8_MAX);
    auto S8 = decodePrimValue({0xFF}, ComponentTypeCode::S8);
    ASSERT_TRUE(S8);
    EXPECT_EQ(std::get<int8_t>(*S8), -1);
    auto U16 = decodePrimValue({0xFF, 0xFF, 0x03}, ComponentTypeCode::U16);
    ASSERT_TRUE(U16);
    EXPECT_EQ(std::get<uint16_t>(*U16), UINT16_MAX);
    // 65536 does not fit `u16`.
    EXPECT_FALSE(decodePrimValue({0x80, 0x80, 0x04}, ComponentTypeCode::U16));
    auto U32 =
        decodePrimValue({0xFF, 0xFF, 0xFF, 0xFF, 0x0F}, ComponentTypeCode::U32);
    ASSERT_TRUE(U32);
    EXPECT_EQ(std::get<uint32_t>(*U32), UINT32_MAX);
    auto U64 = decodePrimValue(
        {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01},
        ComponentTypeCode::U64);
    ASSERT_TRUE(U64);
    EXPECT_EQ(std::get<uint64_t>(*U64), UINT64_MAX);
    auto S64 = decodePrimValue({0x7F}, ComponentTypeCode::S64);
    ASSERT_TRUE(S64);
    EXPECT_EQ(std::get<int64_t>(*S64), -1);
    auto F32 =
        decodePrimValue({0x00, 0x00, 0x80, 0x3F}, ComponentTypeCode::F32);
    ASSERT_TRUE(F32);
    EXPECT_EQ(std::get<float>(*F32), 1.0f);
    auto F64 = decodePrimValue({0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF0, 0x3F},
                               ComponentTypeCode::F64);
    ASSERT_TRUE(F64);
    EXPECT_EQ(std::get<double>(*F64), 1.0);
    // Only the canonical NaN is a value; a truncated payload is malformed.
    EXPECT_TRUE(
        decodePrimValue({0x00, 0x00, 0xC0, 0x7F}, ComponentTypeCode::F32));
    EXPECT_FALSE(
        decodePrimValue({0x01, 0x00, 0xC0, 0x7F}, ComponentTypeCode::F32));
    EXPECT_FALSE(
        decodePrimValue({0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x7F},
                        ComponentTypeCode::F64));
    EXPECT_FALSE(decodePrimValue({0x00, 0x00}, ComponentTypeCode::F32));
  }

  // Records and tuples.
  {
    auto Validate = [](AST::Component::DefValType Type,
                       std::vector<Byte> Data) {
      Validator::Validator V(Conf);
      return V.validate(makeCompWithValue(std::move(Type), std::move(Data)));
    };
    AST::Component::DefValType Record;
    Record.setRecord(AST::Component::RecordTy{
        {{"a", ComponentValType(ComponentTypeCode::U8)},
         {"b", ComponentValType(ComponentTypeCode::Bool)}}});
    EXPECT_TRUE(Validate(Record, {0x07, 0x01}));
    EXPECT_EQ(Validate(Record, {0x07}).error(),
              ErrCode::Value::ComponentMalformedValue);
    EXPECT_FALSE(Validate(Record, {0x07, 0x02}));
    AST::Component::DefValType Tuple;
    Tuple.setTuple(
        AST::Component::TupleTy{{ComponentValType(ComponentTypeCode::U8),
                                 ComponentValType(ComponentTypeCode::S8)}});
    EXPECT_TRUE(Validate(Tuple, {0x01, 0xFF}));
    EXPECT_FALSE(Validate(Tuple, {0x01}));
    // A defined type that names a primitive type decodes like it.
    AST::Component::DefValType Prim;
    Prim.setPrimValType(PrimValType::U8);
    EXPECT_TRUE(Validate(Prim, {0x05}));
    EXPECT_FALSE(Validate(Prim, {}));
  }

  // Variants and enums.
  {
    auto Validate = [](AST::Component::DefValType Type,
                       std::vector<Byte> Data) {
      Validator::Validator V(Conf);
      return V.validate(makeCompWithValue(std::move(Type), std::move(Data)));
    };
    AST::Component::DefValType Variant;
    Variant.setVariant(AST::Component::VariantTy{
        {{"x", ComponentValType(ComponentTypeCode::U8)}, {"y", std::nullopt}}});
    EXPECT_TRUE(Validate(Variant, {0x00, 0x05}));
    EXPECT_TRUE(Validate(Variant, {0x01}));
    // The case index is out of range, or the payload is missing.
    EXPECT_FALSE(Validate(Variant, {0x02}));
    EXPECT_FALSE(Validate(Variant, {0x00}));
    AST::Component::DefValType Enum;
    Enum.setEnum(AST::Component::EnumTy{{"a", "b"}});
    EXPECT_TRUE(Validate(Enum, {0x01}));
    EXPECT_FALSE(Validate(Enum, {0x02}));
  }

  // Lists and maps.
  {
    auto Validate = [](AST::Component::DefValType Type,
                       std::vector<Byte> Data) {
      Validator::Validator V(Conf);
      return V.validate(makeCompWithValue(std::move(Type), std::move(Data)));
    };
    AST::Component::DefValType List;
    List.setList(AST::Component::ListTy{
        ComponentValType(ComponentTypeCode::U16), std::nullopt});
    EXPECT_TRUE(Validate(List, {0x02, 0x01, 0x02}));
    EXPECT_TRUE(Validate(List, {0x00}));
    EXPECT_FALSE(Validate(List, {0x02, 0x01}));
    // A list of a fixed length has no count.
    AST::Component::DefValType Fixed;
    Fixed.setList(
        AST::Component::ListTy{ComponentValType(ComponentTypeCode::U16), 2U});
    EXPECT_TRUE(Validate(Fixed, {0x01, 0x02}));
    EXPECT_FALSE(Validate(Fixed, {0x01}));
    AST::Component::DefValType Map;
    Map.setMap(
        AST::Component::MapTy{ComponentValType(ComponentTypeCode::U8),
                              ComponentValType(ComponentTypeCode::Bool)});
    EXPECT_TRUE(Validate(Map, {0x02, 0x05, 0x01, 0x06, 0x00}));
    EXPECT_FALSE(Validate(Map, {0x01, 0x05}));
  }

  // Flags.
  {
    auto Validate = [](AST::Component::DefValType Type,
                       std::vector<Byte> Data) {
      Validator::Validator V(Conf);
      return V.validate(makeCompWithValue(std::move(Type), std::move(Data)));
    };
    AST::Component::DefValType Flags;
    Flags.setFlags(
        AST::Component::FlagsTy{{"a", "b", "c", "d", "e", "f", "g", "h", "i"}});
    // Nine labels take two bytes.
    EXPECT_TRUE(Validate(Flags, {0x05, 0x01}));
    EXPECT_FALSE(Validate(Flags, {0x05}));
  }

  // Options and results.
  {
    auto Validate = [](AST::Component::DefValType Type,
                       std::vector<Byte> Data) {
      Validator::Validator V(Conf);
      return V.validate(makeCompWithValue(std::move(Type), std::move(Data)));
    };
    AST::Component::DefValType Option;
    Option.setOption(
        AST::Component::OptionTy{ComponentValType(ComponentTypeCode::U8)});
    EXPECT_TRUE(Validate(Option, {0x00}));
    EXPECT_TRUE(Validate(Option, {0x01, 0x09}));
    EXPECT_FALSE(Validate(Option, {0x02}));
    AST::Component::DefValType Result;
    Result.setResult(AST::Component::ResultTy{
        ComponentValType(ComponentTypeCode::U8), std::nullopt});
    EXPECT_TRUE(Validate(Result, {0x00, 0x09}));
    EXPECT_TRUE(Validate(Result, {0x01}));
    EXPECT_FALSE(Validate(Result, {0x02}));
    EXPECT_FALSE(Validate(Result, {0x00}));
  }
}

// Canonical options on the option-bearing built-ins

// Helper: append a canonical definition carrying the given options.
inline AST::Component::Component &
appendCanonWithOptions(AST::Component::Component &Comp, ComponentCanonOpCode Op,
                       std::vector<AST::Component::CanonOpt> Options) {
  auto &CanonSec = appendCanonSection(Comp);
  AST::Component::Canonical C;
  C.setOpCode(Op);
  C.setOptions(std::move(Options));
  CanonSec.getContent().emplace_back(std::move(C));
  return Comp;
}

// Helper: build a Component whose type index 0 is `(stream t?)` or
// `(future t?)`, ready for the stream/future built-ins to name.
inline AST::Component::Component
makeCompWithPayloadType(bool WantStream,
                        std::optional<ComponentTypeCode> Elem) {
  AST::Component::Component Comp;
  Comp.getSections().emplace_back();
  Comp.getSections().back().emplace<AST::Component::TypeSection>();
  auto &TypeSec =
      std::get<AST::Component::TypeSection>(Comp.getSections().back());
  AST::Component::DefValType DVT;
  std::optional<ComponentValType> ElemTy;
  if (Elem.has_value()) {
    ElemTy = ComponentValType(*Elem);
  }
  if (WantStream) {
    DVT.setStream(AST::Component::StreamTy{ElemTy});
  } else {
    DVT.setFuture(AST::Component::FutureTy{ElemTy});
  }
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setDefValType(std::move(DVT));
  return Comp;
}

TEST(ComponentValidatorTest, CanonBuiltinOptions) {
  // Test the options of the canon built-ins.
  //
  //   1.  Task return memory index OOB fails.
  //   2.  Task return rejects async.
  //   3.  Task return rejects post return.
  //   4.  Task return string needs memory.
  //   5.  Stream read memory index OOB fails.
  //   6.  Stream read payload needs memory.
  //   7.  Stream write empty needs no memory.
  //   8.  Future read rejects callback.
  //   9.  Error context new needs memory.

  // Task return memory index OOB fails.
  {
    AST::Component::Component Comp;
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Task__return,
                           {mkOpt(ComponentCanonOptCode::Memory, 0)});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentMemoryIndexOutOfBounds);
  }

  // Task return rejects async.
  {
    AST::Component::Component Comp;
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Task__return,
                           {mkOpt(ComponentCanonOptCode::Async)});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonAsyncOnBuiltin);
  }

  // Task return rejects post return.
  {
    AST::Component::Component Comp;
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Task__return,
                           {mkOpt(ComponentCanonOptCode::PostReturn, 0)});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonPostReturnOnLower);
  }

  // Task return string needs memory.
  {
    AST::Component::Component Comp;
    auto &Sec = appendCanonSection(Comp);
    AST::Component::Canonical C;
    C.setOpCode(ComponentCanonOpCode::Task__return);
    C.setResult(ComponentValType(ComponentTypeCode::String));
    Sec.getContent().emplace_back(std::move(C));
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonMemoryRequired);
  }

  // Stream read memory index OOB fails.
  {
    auto Comp = makeCompWithPayloadType(true, ComponentTypeCode::U32);
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Stream__read,
                           {mkOpt(ComponentCanonOptCode::Memory, 0)});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentMemoryIndexOutOfBounds);
  }

  // Stream read payload needs memory.
  {
    auto Comp = makeCompWithPayloadType(true, ComponentTypeCode::U32);
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Stream__read, {});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonMemoryRequired);
  }

  // Stream write empty needs no memory.
  {
    auto Comp = makeCompWithPayloadType(true, std::nullopt);
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Stream__write, {});
    Validator::Validator V(Conf);
    EXPECT_TRUE(V.validate(Comp));
  }

  // Future read rejects callback.
  {
    auto Comp = makeCompWithPayloadType(false, std::nullopt);
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Future__read,
                           {mkOpt(ComponentCanonOptCode::Callback, 0)});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonCallbackOnLower);
  }

  // Error context new needs memory.
  {
    AST::Component::Component Comp;
    appendCanonWithOptions(Comp, ComponentCanonOpCode::Error_context__new, {});
    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::CanonMemoryRequired);
  }
}

// Component core:type rec groups validate in the component core:type space

TEST(ComponentValidatorTest, CoreTypeRecGroups) {
  // Test core recursive type groups.
  //
  //   1.  Core type sub type with ref checks super.
  //   2.  Core type super index in component space.
  //   3.  Core type rec group forward reference.
  //   4.  Core type sub type ref to module type rejected.
  //   5.  Core type sub type after module type.
  //   6.  Core type sub type depth limit.
  //   7.  Core type aliased super type.
  //   8.  Core type alias keeps identity.

  {
    // (core type (sub (func)))                          ;; core type 0
    // (core type (sub 5 (func (param (ref null 0)))))   ;; FAIL: no core type 5
    // The concrete parameter reference must not exempt the subtype rules.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    auto &CoreTypeSec =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

    std::vector<AST::SubType> ST0;
    ST0.emplace_back();
    ST0.back().setFinal(false);
    ST0.back().getCompositeType().setFunctionType(AST::FunctionType());
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(ST0));

    std::vector<AST::SubType> ST1;
    ST1.emplace_back();
    ST1.back().getSuperTypeIndices().push_back(5);
    AST::FunctionType FT;
    FT.getParamTypes().push_back(ValType(TypeCode::RefNull, 0U));
    ST1.back().getCompositeType().setFunctionType(std::move(FT));
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(ST1));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (core type (sub (func)))     ;; core type 0, non-final
    // (core type (sub 0 (func)))   ;; core type 1 -- PASS
    // The super type index names the component core:type space, not whatever
    // the core FormChecker happens to hold.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    auto &CoreTypeSec =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

    std::vector<AST::SubType> ST0;
    ST0.emplace_back();
    ST0.back().setFinal(false);
    ST0.back().getCompositeType().setFunctionType(AST::FunctionType());
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(ST0));

    std::vector<AST::SubType> ST1;
    ST1.emplace_back();
    ST1.back().getSuperTypeIndices().push_back(0);
    ST1.back().getCompositeType().setFunctionType(AST::FunctionType());
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(ST1));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // (core type (rec
    //   (type (func (param (ref null 1))))   ;; core type 0 -> core type 1
    //   (type (func))))                      ;; core type 1
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    auto &CoreTypeSec =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

    std::vector<AST::SubType> STs;
    STs.emplace_back();
    AST::FunctionType FT;
    FT.getParamTypes().push_back(ValType(TypeCode::RefNull, 1U));
    STs.back().getCompositeType().setFunctionType(std::move(FT));
    STs.back().setRecursiveInfo(0, 2);
    STs.emplace_back();
    STs.back().getCompositeType().setFunctionType(AST::FunctionType());
    STs.back().setRecursiveInfo(1, 2);
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(STs));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // (core type (module))                          ;; core type 0
    // (core type (sub (func (param (ref null 0)))))  ;; FAIL: module type ref
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    auto &CoreTypeSec =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setModuleType(
        std::vector<AST::Component::CoreModuleDecl>{});

    std::vector<AST::SubType> STs;
    STs.emplace_back();
    AST::FunctionType FT;
    FT.getParamTypes().push_back(ValType(TypeCode::RefNull, 0U));
    STs.back().getCompositeType().setFunctionType(std::move(FT));
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(STs));

    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  {
    // (core type (module))         ;; core type 0
    // (core type (sub (func)))     ;; core type 1, non-final
    // (core type (sub 1 (func)))   ;; core type 2 -- PASS
    // (core type (sub 0 (func)))   ;; FAIL: core type 0 is a module type
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    auto &CoreTypeSec =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections().back());

    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setModuleType(
        std::vector<AST::Component::CoreModuleDecl>{});

    std::vector<AST::SubType> ST1;
    ST1.emplace_back();
    ST1.back().setFinal(false);
    ST1.back().getCompositeType().setFunctionType(AST::FunctionType());
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(ST1));

    std::vector<AST::SubType> ST2;
    ST2.emplace_back();
    ST2.back().getSuperTypeIndices().push_back(1);
    ST2.back().getCompositeType().setFunctionType(AST::FunctionType());
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(ST2));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));

    std::vector<AST::SubType> ST3;
    ST3.emplace_back();
    ST3.back().getSuperTypeIndices().push_back(0);
    ST3.back().getCompositeType().setFunctionType(AST::FunctionType());
    CoreTypeSec.getContent().emplace_back();
    CoreTypeSec.getContent().back().setSubTypes(std::move(ST3));

    auto Res = V.validate(Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentUnknownModule);
  }

  {
    // (core type (sub (func)))       ;; core type 0
    // (core type (sub 0 (func)))     ;; core type 1
    // ...                            ;; each type extends the one before it
    // (core type (sub 62 (func)))    ;; core type 63 -- PASS: 63 super types
    // (component
    //   (core type (sub (func)))     ;; core types 0 to 62 without a super type
    //   ...
    //   (core type (sub 62 (func)))  ;; core type 63
    //   (core type (sub 63 (func)))) ;; PASS: the depth counts per component
    // (component
    //   (alias outer 1 62 (core type))
    //   (core type (sub 0 (func))))  ;; PASS: 63 super types through the alias
    // (core type (sub 63 (func)))    ;; FAIL: 64 super types
    auto AddSubType = [](AST::Component::Component &C,
                         std::optional<uint32_t> Super) {
      C.getSections().emplace_back();
      C.getSections().back().emplace<AST::Component::CoreTypeSection>();
      auto &CoreTypeSec =
          std::get<AST::Component::CoreTypeSection>(C.getSections().back());
      std::vector<AST::SubType> STs;
      STs.emplace_back();
      STs.back().setFinal(false);
      if (Super) {
        STs.back().getSuperTypeIndices().push_back(*Super);
      }
      STs.back().getCompositeType().setFunctionType(AST::FunctionType());
      CoreTypeSec.getContent().emplace_back();
      CoreTypeSec.getContent().back().setSubTypes(std::move(STs));
    };

    AST::Component::Component Comp;
    AddSubType(Comp, std::nullopt);
    for (uint32_t I = 1; I <= 63; I++) {
      AddSubType(Comp, I - 1);
    }

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();
    auto &CompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections().back());
    CompSec.getContent() = std::make_unique<AST::Component::Component>();
    for (uint32_t I = 0; I <= 62; I++) {
      AddSubType(*CompSec.getContent(), std::nullopt);
    }
    AddSubType(*CompSec.getContent(), 62);
    AddSubType(*CompSec.getContent(), 63);

    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();
    auto &AliasCompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections().back());
    AliasCompSec.getContent() = std::make_unique<AST::Component::Component>();
    auto &Inner = AliasCompSec.getContent()->getSections();
    Inner.emplace_back();
    Inner.back().emplace<AST::Component::AliasSection>();
    auto &AliasSec = std::get<AST::Component::AliasSection>(Inner.back());
    AliasSec.getContent().emplace_back();
    auto &A = AliasSec.getContent().back();
    A.setTargetType(AST::Component::Alias::TargetType::Outer);
    A.getSort().setIsCore(true);
    A.getSort().setCoreSortType(AST::Component::Sort::CoreSortType::Type);
    A.setOuter(1U, 62U);
    AddSubType(*AliasCompSec.getContent(), 0);

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));

    AddSubType(Comp, 63);
    auto Res = V.validate(Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::InvalidSubType);
  }

  {
    // Outer: (core type (sub (func)))        ;; core type 0, non-final
    //        (core type (sub 0 (func)))      ;; core type 1, non-final
    // Inner: (core type (module))            ;; core type 0 -- not a sub type
    //        (alias outer 1 1 (core type))   ;; core type 1, super type index 0
    //        (core type (sub 1 (func)))      ;; PASS: 0 names the outer type
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::CoreTypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();

    auto &OuterTypes =
        std::get<AST::Component::CoreTypeSection>(Comp.getSections()[0]);
    std::vector<AST::SubType> OuterST0;
    OuterST0.emplace_back();
    OuterST0.back().setFinal(false);
    OuterST0.back().getCompositeType().setFunctionType(AST::FunctionType());
    OuterTypes.getContent().emplace_back();
    OuterTypes.getContent().back().setSubTypes(std::move(OuterST0));
    std::vector<AST::SubType> OuterST1;
    OuterST1.emplace_back();
    OuterST1.back().setFinal(false);
    OuterST1.back().getSuperTypeIndices().push_back(0);
    OuterST1.back().getCompositeType().setFunctionType(AST::FunctionType());
    OuterTypes.getContent().emplace_back();
    OuterTypes.getContent().back().setSubTypes(std::move(OuterST1));

    auto &CompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections()[1]);
    CompSec.getContent() = std::make_unique<AST::Component::Component>();
    auto &Inner = CompSec.getContent()->getSections();
    Inner.emplace_back();
    Inner.back().emplace<AST::Component::CoreTypeSection>();
    Inner.emplace_back();
    Inner.back().emplace<AST::Component::AliasSection>();
    Inner.emplace_back();
    Inner.back().emplace<AST::Component::CoreTypeSection>();

    auto &InnerTypes0 = std::get<AST::Component::CoreTypeSection>(Inner[0]);
    InnerTypes0.getContent().emplace_back();
    InnerTypes0.getContent().back().setModuleType(
        std::vector<AST::Component::CoreModuleDecl>{});

    auto &AliasSec = std::get<AST::Component::AliasSection>(Inner[1]);
    AliasSec.getContent().emplace_back();
    auto &A = AliasSec.getContent().back();
    A.setTargetType(AST::Component::Alias::TargetType::Outer);
    A.getSort().setIsCore(true);
    A.getSort().setCoreSortType(AST::Component::Sort::CoreSortType::Type);
    A.setOuter(1U, 1U);

    auto &InnerTypes2 = std::get<AST::Component::CoreTypeSection>(Inner[2]);
    std::vector<AST::SubType> InnerST;
    InnerST.emplace_back();
    InnerST.back().getSuperTypeIndices().push_back(1);
    InnerST.back().getCompositeType().setFunctionType(AST::FunctionType());
    InnerTypes2.getContent().emplace_back();
    InnerTypes2.getContent().back().setSubTypes(std::move(InnerST));

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // The aliased type has a super type in the outer component.
    // (component
    //   (core type (struct))
    //   (core type (sub (struct)))
    //   (core type (sub 1 (struct)))
    //   (component
    //     (alias outer 1 2 (core type))
    //     (core type (sub 0 (struct)))))
    std::array<WasmEdge::Byte, 51> SuperWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x0e, 0x03,
        0x5f, 0x00, 0x00, 0x50, 0x00, 0x5f, 0x00, 0x00, 0x50, 0x01, 0x01,
        0x5f, 0x00, 0x04, 0x19, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01,
        0x00, 0x06, 0x06, 0x01, 0x00, 0x10, 0x02, 0x01, 0x02, 0x03, 0x07,
        0x01, 0x00, 0x50, 0x01, 0x00, 0x5f, 0x00};
    // The field of an aliased type names the other aliased type.
    // (component
    //   (core type (sub (struct)))
    //   (core type (sub (struct (field (ref null 0)))))
    //   (component
    //     (core type (struct))
    //     (alias outer 1 0 (core type))
    //     (alias outer 1 1 (core type))
    //     (core type (sub 2 (struct (field (ref null 1)))))))
    std::array<WasmEdge::Byte, 64> FieldWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x0e, 0x02,
        0x00, 0x50, 0x00, 0x5f, 0x00, 0x00, 0x50, 0x00, 0x5f, 0x01, 0x63,
        0x00, 0x00, 0x04, 0x26, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01,
        0x00, 0x03, 0x03, 0x01, 0x5f, 0x00, 0x06, 0x0b, 0x02, 0x00, 0x10,
        0x02, 0x01, 0x00, 0x00, 0x10, 0x02, 0x01, 0x01, 0x03, 0x0a, 0x01,
        0x00, 0x50, 0x01, 0x02, 0x5f, 0x01, 0x63, 0x01, 0x00};
    for (const auto &[Name, Wasm] :
         {std::make_pair("super type", Span<const uint8_t>(SuperWasm)),
          std::make_pair("field type", Span<const uint8_t>(FieldWasm))}) {
      SCOPED_TRACE(Name);
      Loader::Loader Loader(Conf);
      auto Unit = Loader.parseWasmUnit(Wasm);
      ASSERT_TRUE(Unit);
      auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
      Validator::Validator V(Conf);
      EXPECT_TRUE(V.validate(*Comp));
    }

    // The field names a type of the inner component, no sub type of the outer.
    // (component
    //   (core type (sub (struct)))
    //   (core type (sub (struct (field (ref null 0)))))
    //   (component
    //     (core type (struct))
    //     (alias outer 1 1 (core type))
    //     (core type (sub 1 (struct (field (ref null 0)))))))
    std::array<WasmEdge::Byte, 59> OtherWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x0e, 0x02, 0x00,
        0x50, 0x00, 0x5f, 0x00, 0x00, 0x50, 0x00, 0x5f, 0x01, 0x63, 0x00, 0x00,
        0x04, 0x21, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x03,
        0x01, 0x5f, 0x00, 0x06, 0x06, 0x01, 0x00, 0x10, 0x02, 0x01, 0x01, 0x03,
        0x0a, 0x01, 0x00, 0x50, 0x01, 0x01, 0x5f, 0x01, 0x63, 0x00, 0x00};
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(OtherWasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::InvalidSubType);
  }
}

// Resource identities carried by stream/future payloads

TEST(ComponentValidatorTest, OuterAliasOwnPayloadRejected) {
  // Test outer aliases with an own payload.
  //
  //   1.  Outer alias future of own rejected.
  //   2.  Outer alias stream of own rejected.

  {
    // (type (resource))     ;; type 0
    // (type (own 0))        ;; type 1
    // (type (future 1))     ;; type 2
    // (component
    //   (alias outer 1 2 (type)))   ;; FAIL: free resource identity
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();

    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections()[0]);
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setResourceType(AST::Component::ResourceType());
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType Own;
    Own.setOwn(AST::Component::OwnTy{0});
    TypeSec.getContent().back().setDefValType(std::move(Own));
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType Fut;
    Fut.setFuture(AST::Component::FutureTy{ComponentValType(1U)});
    TypeSec.getContent().back().setDefValType(std::move(Fut));

    auto &CompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections()[1]);
    CompSec.getContent() = std::make_unique<AST::Component::Component>();
    CompSec.getContent()->getSections().emplace_back();
    CompSec.getContent()
        ->getSections()
        .back()
        .emplace<AST::Component::AliasSection>();
    auto &AliasSec = std::get<AST::Component::AliasSection>(
        CompSec.getContent()->getSections().back());
    AliasSec.getContent().emplace_back();
    auto &A = AliasSec.getContent().back();
    A.setTargetType(AST::Component::Alias::TargetType::Outer);
    A.getSort().setSortType(AST::Component::Sort::SortType::Type);
    A.setOuter(1U, 2U);

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentAliasResourceLeak);
  }

  {
    // Same as above with `(stream (own 0))` in place of the future.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::ComponentSection>();

    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections()[0]);
    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setResourceType(AST::Component::ResourceType());
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType Own;
    Own.setOwn(AST::Component::OwnTy{0});
    TypeSec.getContent().back().setDefValType(std::move(Own));
    TypeSec.getContent().emplace_back();
    AST::Component::DefValType Str;
    Str.setStream(AST::Component::StreamTy{ComponentValType(1U)});
    TypeSec.getContent().back().setDefValType(std::move(Str));

    auto &CompSec =
        std::get<AST::Component::ComponentSection>(Comp.getSections()[1]);
    CompSec.getContent() = std::make_unique<AST::Component::Component>();
    CompSec.getContent()->getSections().emplace_back();
    CompSec.getContent()
        ->getSections()
        .back()
        .emplace<AST::Component::AliasSection>();
    auto &AliasSec = std::get<AST::Component::AliasSection>(
        CompSec.getContent()->getSections().back());
    AliasSec.getContent().emplace_back();
    auto &A = AliasSec.getContent().back();
    A.setTargetType(AST::Component::Alias::TargetType::Outer);
    A.getSort().setSortType(AST::Component::Sort::SortType::Type);
    A.setOuter(1U, 2U);

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentAliasResourceLeak);
  }
}

// Shape nesting is bounded like value-type nesting

TEST(ComponentValidatorTest, InstanceChainDepthLimit) {
  // Test the depth limit of instance chains.
  //
  //   1.  Instance type chain exceeds depth limit.
  //   2.  Shallow instance type chain passes.
  //   3.  Inline instance chain exceeds depth limit.

  {
    // type 0:   (instance)
    // type k:   (instance (export "x" (instance (type k-1))))
    // Each level nests one more shape, so the chain must hit the depth limit
    // instead of recursing without bound.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(AST::Component::InstanceType());
    for (uint32_t I = 1; I < 120; ++I) {
      std::vector<AST::Component::InstanceDecl> Decls;
      // alias outer 1 (I-1) (type) — the body's own type 0.
      AST::Component::Alias A;
      A.setTargetType(AST::Component::Alias::TargetType::Outer);
      A.getSort().setSortType(AST::Component::Sort::SortType::Type);
      A.setOuter(1U, I - 1);
      AST::Component::InstanceDecl DA;
      DA.setAlias(std::move(A));
      Decls.push_back(std::move(DA));
      // export "x" (instance (type 0))
      AST::Component::ExportDecl Exp;
      Exp.getName() = "x";
      Exp.getExternDesc().setInstanceTypeIdx(0);
      AST::Component::InstanceDecl DE;
      DE.setExport(std::move(Exp));
      Decls.push_back(std::move(DE));
      AST::Component::InstanceType IT;
      IT.setDecl(std::move(Decls));
      TypeSec.getContent().emplace_back();
      TypeSec.getContent().back().setInstanceType(std::move(IT));
    }

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentTypeNestingDepth);
  }

  {
    // The same chain, well inside the limit, still validates.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::TypeSection>();
    auto &TypeSec =
        std::get<AST::Component::TypeSection>(Comp.getSections().back());

    TypeSec.getContent().emplace_back();
    TypeSec.getContent().back().setInstanceType(AST::Component::InstanceType());
    for (uint32_t I = 1; I < 40; ++I) {
      std::vector<AST::Component::InstanceDecl> Decls;
      // alias outer 1 (I-1) (type) — the body's own type 0.
      AST::Component::Alias A;
      A.setTargetType(AST::Component::Alias::TargetType::Outer);
      A.getSort().setSortType(AST::Component::Sort::SortType::Type);
      A.setOuter(1U, I - 1);
      AST::Component::InstanceDecl DA;
      DA.setAlias(std::move(A));
      Decls.push_back(std::move(DA));
      // export "x" (instance (type 0))
      AST::Component::ExportDecl Exp;
      Exp.getName() = "x";
      Exp.getExternDesc().setInstanceTypeIdx(0);
      AST::Component::InstanceDecl DE;
      DE.setExport(std::move(Exp));
      Decls.push_back(std::move(DE));
      AST::Component::InstanceType IT;
      IT.setDecl(std::move(Decls));
      TypeSec.getContent().emplace_back();
      TypeSec.getContent().back().setInstanceType(std::move(IT));
    }

    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }

  {
    // instance 0: (instance)
    // instance k: (instance (export "x" (instance k-1)))
    // Inline instances mint shapes too, so they carry the same bound.
    AST::Component::Component Comp;
    Comp.getSections().emplace_back();
    Comp.getSections().back().emplace<AST::Component::InstanceSection>();
    auto &InstSec =
        std::get<AST::Component::InstanceSection>(Comp.getSections().back());

    InstSec.getContent().emplace_back();
    InstSec.getContent().back().setInlineExports({});
    for (uint32_t I = 1; I < 120; ++I) {
      AST::Component::InlineExport Exp;
      Exp.getName() = "x";
      Exp.getSortIdx().getSort().setIsCore(false);
      Exp.getSortIdx().getSort().setSortType(
          AST::Component::Sort::SortType::Instance);
      Exp.getSortIdx().setIdx(I - 1);
      InstSec.getContent().emplace_back();
      InstSec.getContent().back().setInlineExports({Exp});
    }

    Validator::Validator V(Conf);
    auto Res = V.validate(Comp);
    EXPECT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentTypeNestingDepth);
  }
}

// Async and sync function types do not satisfy each other

// Builds `(component (type (func async?)) (import "g" (func (type 0)))
//                    (component (type (func async?)) (import "f" (func 0)))
//                    (instance (instantiate 0 (with "f" (func 0)))))`.
inline AST::Component::Component makeAsyncArgComponent(bool OuterAsync,
                                                       bool InnerAsync) {
  AST::Component::Component Comp;
  for (uint32_t I = 0; I < 4; ++I) {
    Comp.getSections().emplace_back();
  }
  Comp.getSections()[0].emplace<AST::Component::TypeSection>();
  Comp.getSections()[1].emplace<AST::Component::ImportSection>();
  Comp.getSections()[2].emplace<AST::Component::ComponentSection>();
  Comp.getSections()[3].emplace<AST::Component::InstanceSection>();

  auto &TypeSec = std::get<AST::Component::TypeSection>(Comp.getSections()[0]);
  AST::Component::FuncType OuterFT;
  OuterFT.setAsync(OuterAsync);
  TypeSec.getContent().emplace_back();
  TypeSec.getContent().back().setFuncType(std::move(OuterFT));

  auto &ImpSec = std::get<AST::Component::ImportSection>(Comp.getSections()[1]);
  ImpSec.getContent().emplace_back();
  ImpSec.getContent().back().getName() = "g";
  ImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

  auto &CompSec =
      std::get<AST::Component::ComponentSection>(Comp.getSections()[2]);
  CompSec.getContent() = std::make_unique<AST::Component::Component>();
  auto &Inner = CompSec.getContent()->getSections();
  Inner.emplace_back();
  Inner.back().emplace<AST::Component::TypeSection>();
  Inner.emplace_back();
  Inner.back().emplace<AST::Component::ImportSection>();
  auto &InnerTypeSec = std::get<AST::Component::TypeSection>(Inner[0]);
  AST::Component::FuncType InnerFT;
  InnerFT.setAsync(InnerAsync);
  InnerTypeSec.getContent().emplace_back();
  InnerTypeSec.getContent().back().setFuncType(std::move(InnerFT));
  auto &InnerImpSec = std::get<AST::Component::ImportSection>(Inner[1]);
  InnerImpSec.getContent().emplace_back();
  InnerImpSec.getContent().back().getName() = "f";
  InnerImpSec.getContent().back().getDesc().setFuncTypeIdx(0);

  auto &InstSec =
      std::get<AST::Component::InstanceSection>(Comp.getSections()[3]);
  InstSec.getContent().emplace_back();
  AST::Component::InstantiateArg<AST::Component::SortIndex> Arg;
  Arg.getName() = "f";
  Arg.getIndex().getSort().setIsCore(false);
  Arg.getIndex().getSort().setSortType(AST::Component::Sort::SortType::Func);
  Arg.getIndex().setIdx(0);
  InstSec.getContent().back().setInstantiateArgs(0U, {Arg});
  return Comp;
}

TEST(ComponentValidatorTest, AsyncFuncImportMatch) {
  // Test matching async function imports.
  //
  //   1.  Sync func mismatches async import.
  //   2.  Async func mismatches sync import.
  //   3.  Async func satisfies async import.

  // Sync func mismatches async import.
  {
    auto Comp = makeAsyncArgComponent(false, true);
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Async func mismatches sync import.
  {
    auto Comp = makeAsyncArgComponent(true, false);
    Validator::Validator V(Conf);
    ASSERT_FALSE(V.validate(Comp));
  }

  // Async func satisfies async import.
  {
    auto Comp = makeAsyncArgComponent(true, true);
    Validator::Validator V(Conf);
    ASSERT_TRUE(V.validate(Comp));
  }
}

TEST(ComponentValidatorTest, BuiltinCoreFuncTypeFollowsAddressType) {
  const ValType I32(TypeCode::I32);
  const ValType I64(TypeCode::I64);
  const auto Read64 = AST::Component::Canonical::getBuiltinCoreFuncType(
      ComponentCanonOpCode::Stream__read, I64);
  EXPECT_EQ(Read64.first, (std::vector<ValType>{I32, I64, I64}));
  EXPECT_EQ(Read64.second, (std::vector<ValType>{I64}));
  const auto Wait32 = AST::Component::Canonical::getBuiltinCoreFuncType(
      ComponentCanonOpCode::Waitable_set__wait, I32);
  EXPECT_EQ(Wait32.first, (std::vector<ValType>{I32, I32}));
  EXPECT_EQ(Wait32.second, (std::vector<ValType>{I32}));
  const auto NewIndirect64 = AST::Component::Canonical::getBuiltinCoreFuncType(
      ComponentCanonOpCode::Thread__new_indirect, I64);
  EXPECT_EQ(NewIndirect64.first, (std::vector<ValType>{I64, I32}));
  const auto NewIndirectContext64 =
      AST::Component::Canonical::getBuiltinCoreFuncType(
          ComponentCanonOpCode::Thread__new_indirect, I32, I64);
  EXPECT_EQ(NewIndirectContext64.first, (std::vector<ValType>{I32, I64}));
}

// A borrow lowered into the component that defines a `(rep i64)` resource is
// its i64 representation; a lowered function keeps the i32 handle.
TEST(ComponentValidatorTest, BorrowOfRepI64ResourceLiftsAsI64) {
  // (component
  //   (type $r (resource (rep i64)))
  //   (export $r2 "r" (type $r))
  //   (core module $m (func (export "f") (param i64)))
  //   (core instance $i (instantiate $m))
  //   (func (export "f") (param "h" (borrow $r2))
  //     (canon lift (core func $i "f"))))
  std::array<WasmEdge::Byte, 156> RepI64Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x04, 0x01, 0x3f,
      0x7e, 0x00, 0x0b, 0x07, 0x01, 0x00, 0x01, 0x72, 0x03, 0x00, 0x00, 0x01,
      0x2b, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x01, 0x7e, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
      0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b, 0x00, 0x09, 0x04,
      0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00,
      0x00, 0x00, 0x07, 0x0a, 0x02, 0x68, 0x01, 0x40, 0x01, 0x01, 0x68, 0x02,
      0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66, 0x08,
      0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x0b, 0x07, 0x01, 0x00, 0x01,
      0x66, 0x01, 0x00, 0x00, 0x00, 0x2a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f,
      0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00,
      0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01,
      0x69, 0x01, 0x09, 0x03, 0x02, 0x00, 0x01, 0x72, 0x01, 0x02, 0x72, 0x32};
  // The same component with a core function taking an i32 handle.
  // (component
  //   (type $r (resource (rep i64)))
  //   (export $r2 "r" (type $r))
  //   (core module $m (func (export "f") (param i32)))
  //   (core instance $i (instantiate $m))
  //   (func (export "f") (param "h" (borrow $r2))
  //     (canon lift (core func $i "f"))))
  std::array<WasmEdge::Byte, 156> HandleI32Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x04, 0x01, 0x3f,
      0x7e, 0x00, 0x0b, 0x07, 0x01, 0x00, 0x01, 0x72, 0x03, 0x00, 0x00, 0x01,
      0x2b, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x01, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
      0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b, 0x00, 0x09, 0x04,
      0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00,
      0x00, 0x00, 0x07, 0x0a, 0x02, 0x68, 0x01, 0x40, 0x01, 0x01, 0x68, 0x02,
      0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66, 0x08,
      0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x03, 0x0b, 0x07, 0x01, 0x00, 0x01,
      0x66, 0x01, 0x00, 0x00, 0x00, 0x2a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f,
      0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00,
      0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01,
      0x69, 0x01, 0x09, 0x03, 0x02, 0x00, 0x01, 0x72, 0x01, 0x02, 0x72, 0x32};
  // (component
  //   (type $r (resource (rep i64)))
  //   (core module $m (func (export "f") (param i64)))
  //   (core instance $i (instantiate $m))
  //   (func $f (param "h" (borrow $r)) (canon lift (core func $i "f")))
  //   (core func $g (canon lower (func $f)))
  //   (core module $n (import "" "g" (func (param i32))))
  //   (core instance
  //     (instantiate $n (with "" (instance (export "g" (func $g)))))))
  std::array<WasmEdge::Byte, 207> LoweredWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x04, 0x01, 0x3f,
      0x7e, 0x00, 0x01, 0x2b, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x05, 0x01, 0x60, 0x01, 0x7e, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07,
      0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b,
      0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02,
      0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x0a, 0x02, 0x68, 0x00, 0x40, 0x01,
      0x01, 0x68, 0x01, 0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01, 0x00,
      0x01, 0x66, 0x08, 0x0a, 0x02, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x00,
      0x00, 0x00, 0x01, 0x22, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x05, 0x01, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x06, 0x01, 0x00, 0x01,
      0x67, 0x00, 0x00, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02,
      0x01, 0x6e, 0x02, 0x0d, 0x02, 0x01, 0x01, 0x01, 0x67, 0x00, 0x01, 0x00,
      0x01, 0x01, 0x00, 0x12, 0x01, 0x00, 0x38, 0x0e, 0x63, 0x6f, 0x6d, 0x70,
      0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06,
      0x00, 0x00, 0x01, 0x01, 0x01, 0x67, 0x01, 0x09, 0x00, 0x11, 0x02, 0x00,
      0x01, 0x6d, 0x01, 0x01, 0x6e, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01,
      0x69, 0x01, 0x05, 0x01, 0x01, 0x00, 0x01, 0x66, 0x01, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x72};
  auto Validate = [](Span<const uint8_t> Wasm) -> Expect<void> {
    Loader::Loader Loader(Conf);
    EXPECTED_TRY(auto Unit, Loader.parseWasmUnit(Wasm));
    Validator::Validator V(Conf);
    return V.validate(
        *std::get<std::unique_ptr<AST::Component::Component>>(Unit));
  };
  EXPECT_TRUE(Validate(RepI64Wasm));
  auto Res = Validate(HandleI32Wasm);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::CanonLoweredParamsMismatch);
  EXPECT_TRUE(Validate(LoweredWasm));
}

TEST(ComponentValidatorTest, CanonLiftCoreFuncs) {
  // Test the core functions that canon lift names.
  //
  //   1.  Core function index out of bounds.
  //   2.  Post-return function index out of bounds.
  //   3.  Post-return function with async.
  //   4.  Callback function index out of bounds.
  //   5.  Callback function of another type.

  // Core function index out of bounds.
  // (component
  //   (func (export "f") (canon lift (core func 7))))
  std::array<WasmEdge::Byte, 32> CalleeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x05, 0x01,
      0x40, 0x00, 0x01, 0x00, 0x08, 0x06, 0x01, 0x00, 0x00, 0x07, 0x00,
      0x00, 0x0b, 0x07, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00};
  // Post-return function index out of bounds.
  // (component
  //   (core module $m (func (export "f")))
  //   (core instance $i (instantiate $m))
  //   (func (export "f")
  //     (canon lift (core func $i "f") (post-return (core func 7)))))
  std::array<WasmEdge::Byte, 126> PostReturnWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2a, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
      0x04, 0x01, 0x02, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x05,
      0x01, 0x40, 0x00, 0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01, 0x00,
      0x01, 0x66, 0x08, 0x08, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x07, 0x00,
      0x0b, 0x07, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00, 0x00, 0x1f, 0x0e,
      0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61,
      0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06,
      0x00, 0x12, 0x01, 0x00, 0x01, 0x69};
  // Post-return function with async.
  // (component
  //   (core module $m
  //     (func (export "f"))
  //     (func (export "p")))
  //   (core instance $i (instantiate $m))
  //   (func (export "f") async
  //     (canon lift (core func $i "f") async
  //       (post-return (core func $i "p")))))
  std::array<WasmEdge::Byte, 141> AsyncPostReturnWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x32, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
      0x03, 0x03, 0x02, 0x00, 0x00, 0x07, 0x09, 0x02, 0x01, 0x66, 0x00, 0x00,
      0x01, 0x70, 0x00, 0x01, 0x0a, 0x07, 0x02, 0x02, 0x00, 0x0b, 0x02, 0x00,
      0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d,
      0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x05, 0x01, 0x43, 0x00, 0x01,
      0x00, 0x06, 0x0d, 0x02, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66, 0x00, 0x00,
      0x01, 0x00, 0x01, 0x70, 0x08, 0x09, 0x01, 0x00, 0x00, 0x00, 0x02, 0x06,
      0x05, 0x01, 0x00, 0x0b, 0x07, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00,
      0x00, 0x1f, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74,
      0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01,
      0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69};
  // Callback function index out of bounds.
  // (component
  //   (core module $m (func (export "f") (result i32) (i32.const 0)))
  //   (core instance $i (instantiate $m))
  //   (func (export "f") async
  //     (canon lift (core func $i "f") async (callback (core func 7)))))
  std::array<WasmEdge::Byte, 130> CallbackWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2d, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x00, 0x01,
      0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00,
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e,
      0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00,
      0x00, 0x07, 0x05, 0x01, 0x43, 0x00, 0x01, 0x00, 0x06, 0x07, 0x01, 0x00,
      0x00, 0x01, 0x00, 0x01, 0x66, 0x08, 0x09, 0x01, 0x00, 0x00, 0x00, 0x02,
      0x06, 0x07, 0x07, 0x00, 0x0b, 0x07, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00,
      0x00, 0x00, 0x1f, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e,
      0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00,
      0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69};
  // Callback function of another type.
  // (component
  //   (core module $m (func (export "f") (result i32) (i32.const 0)))
  //   (core instance $i (instantiate $m))
  //   (func (export "f") async
  //     (canon lift (core func $i "f") async (callback (core func $i "f")))))
  std::array<WasmEdge::Byte, 136> CallbackTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2d, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x00, 0x01,
      0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00,
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e,
      0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00,
      0x00, 0x07, 0x05, 0x01, 0x43, 0x00, 0x01, 0x00, 0x06, 0x0d, 0x02, 0x00,
      0x00, 0x01, 0x00, 0x01, 0x66, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66, 0x08,
      0x09, 0x01, 0x00, 0x00, 0x00, 0x02, 0x06, 0x07, 0x01, 0x00, 0x0b, 0x07,
      0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00, 0x00, 0x1f, 0x0e, 0x63, 0x6f,
      0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65,
      0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00, 0x12,
      0x01, 0x00, 0x01, 0x69};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {CalleeWasm, ErrCode::Value::ComponentFunctionIndexOutOfBounds},
      {PostReturnWasm, ErrCode::Value::ComponentFunctionIndexOutOfBounds},
      {AsyncPostReturnWasm, ErrCode::Value::CanonPostReturnWithAsync},
      {CallbackWasm, ErrCode::Value::ComponentInvalidIndex},
      {CallbackTypeWasm, ErrCode::Value::CanonCallbackSignature},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }
}

TEST(ComponentValidatorTest, CanonBuiltinImmediates) {
  // Test the options and the immediates of canon built-ins from binaries.
  //
  //   1.  Task return rejects realloc.
  //   2.  Error context built-ins take a memory and realloc.
  //   3.  Waitable set wait memory index out of bounds.
  //   4.  Thread new indirect start type takes an i64 context.
  //   5.  Thread new indirect start type takes no other type.
  //   6.  Thread new indirect start type takes no result.
  //   7.  Thread new indirect start type is a function type.
  //   8.  Thread new indirect table index out of bounds.
  //   9.  Thread new indirect i64 context needs memory64.

  // Task return rejects realloc.
  // (component
  //   (core module $m
  //     (memory (export "mem") 1)
  //     (func (export "realloc") (param i32 i32 i32 i32) (result i32)
  //       (i32.const 0)))
  //   (core instance $i (instantiate $m))
  //   (core func (canon task.return (result u32)
  //     (memory (core memory $i "mem")) (realloc (core func $i "realloc")))))
  std::array<WasmEdge::Byte, 149> TaskReturnWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x42, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x01, 0x60, 0x04, 0x7f,
      0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x07, 0x11, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x07,
      0x72, 0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x00, 0x00, 0x0a, 0x06, 0x01,
      0x04, 0x00, 0x41, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x15,
      0x02, 0x00, 0x02, 0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x00, 0x00, 0x01,
      0x00, 0x07, 0x72, 0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x08, 0x09, 0x01,
      0x09, 0x00, 0x79, 0x02, 0x03, 0x00, 0x04, 0x00, 0x00, 0x1f, 0x0e, 0x63,
      0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00,
      0x12, 0x01, 0x00, 0x01, 0x69};
  // Error context built-ins take a memory and realloc.
  // (component
  //   (core module $m
  //     (memory (export "mem") 1)
  //     (func (export "realloc") (param i32 i32 i32 i32) (result i32)
  //       (i32.const 0)))
  //   (core instance $i (instantiate $m))
  //   (core func (canon error-context.new (memory (core memory $i "mem"))))
  //   (core func (canon error-context.debug-message
  //     (memory (core memory $i "mem")) (realloc (core func $i "realloc"))))
  //   (core func (canon error-context.drop)))
  std::array<WasmEdge::Byte, 166> ErrorContextWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x42, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x01, 0x60, 0x04, 0x7f,
      0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x07, 0x11, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x07,
      0x72, 0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x00, 0x00, 0x0a, 0x06, 0x01,
      0x04, 0x00, 0x41, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x09,
      0x01, 0x00, 0x02, 0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x08, 0x05, 0x01,
      0x1c, 0x01, 0x03, 0x00, 0x06, 0x15, 0x02, 0x00, 0x02, 0x01, 0x00, 0x03,
      0x6d, 0x65, 0x6d, 0x00, 0x00, 0x01, 0x00, 0x07, 0x72, 0x65, 0x61, 0x6c,
      0x6c, 0x6f, 0x63, 0x08, 0x08, 0x02, 0x1d, 0x02, 0x03, 0x01, 0x04, 0x01,
      0x1e, 0x00, 0x1f, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e,
      0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00,
      0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69};
  // Waitable set wait memory index out of bounds.
  // (component
  //   (core func (canon waitable-set.wait (memory 3))))
  std::array<WasmEdge::Byte, 14> WaitMemoryWasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                                0x00, 0x01, 0x00, 0x08, 0x04,
                                                0x01, 0x20, 0x00, 0x03};
  // Thread new indirect start type takes an i64 context.
  // (component
  //   (core type $start (func (param i64)))
  //   (core module $m (table (export "t") 1 funcref))
  //   (core instance $i (instantiate $m))
  //   (core func (canon thread.new-indirect $start (core table $i "t"))))
  std::array<WasmEdge::Byte, 115> ThreadStartWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x05, 0x01, 0x60,
      0x01, 0x7e, 0x00, 0x01, 0x20, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x05, 0x01, 0x01, 0x74,
      0x01, 0x00, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01,
      0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x07, 0x01, 0x00, 0x01,
      0x01, 0x00, 0x01, 0x74, 0x08, 0x04, 0x01, 0x27, 0x00, 0x00, 0x00, 0x2b,
      0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
      0x61, 0x6d, 0x65, 0x01, 0x0a, 0x00, 0x10, 0x01, 0x00, 0x05, 0x73, 0x74,
      0x61, 0x72, 0x74, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01,
      0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69};
  // Thread new indirect start type takes no other type.
  // (component
  //   (core type $start (func (param f32)))
  //   (core module $m (table (export "t") 1 funcref))
  //   (core instance $i (instantiate $m))
  //   (core func (canon thread.new-indirect $start (core table $i "t"))))
  std::array<WasmEdge::Byte, 115> ThreadStartTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x05, 0x01, 0x60,
      0x01, 0x7d, 0x00, 0x01, 0x20, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x05, 0x01, 0x01, 0x74,
      0x01, 0x00, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01,
      0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x07, 0x01, 0x00, 0x01,
      0x01, 0x00, 0x01, 0x74, 0x08, 0x04, 0x01, 0x27, 0x00, 0x00, 0x00, 0x2b,
      0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
      0x61, 0x6d, 0x65, 0x01, 0x0a, 0x00, 0x10, 0x01, 0x00, 0x05, 0x73, 0x74,
      0x61, 0x72, 0x74, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01,
      0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69};
  // Thread new indirect start type takes no result.
  // (component
  //   (core type $start (func (param i32) (result i32)))
  //   (core module $m (table (export "t") 1 funcref))
  //   (core instance $i (instantiate $m))
  //   (core func (canon thread.new-indirect $start (core table $i "t"))))
  std::array<WasmEdge::Byte, 116> ThreadStartResultWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x06, 0x01, 0x60,
      0x01, 0x7f, 0x01, 0x7f, 0x01, 0x20, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00,
      0x00, 0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x05, 0x01, 0x01,
      0x74, 0x01, 0x00, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02,
      0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x07, 0x01, 0x00,
      0x01, 0x01, 0x00, 0x01, 0x74, 0x08, 0x04, 0x01, 0x27, 0x00, 0x00, 0x00,
      0x2b, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d,
      0x6e, 0x61, 0x6d, 0x65, 0x01, 0x0a, 0x00, 0x10, 0x01, 0x00, 0x05, 0x73,
      0x74, 0x61, 0x72, 0x74, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d,
      0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69};
  // Thread new indirect start type is a function type.
  // (component
  //   (core type $start (module))
  //   (core module $m (table (export "t") 1 funcref))
  //   (core instance $i (instantiate $m))
  //   (core func (canon thread.new-indirect $start (core table $i "t"))))
  std::array<WasmEdge::Byte, 113> ThreadStartModuleWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x03, 0x01, 0x50,
      0x00, 0x01, 0x20, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x04,
      0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x05, 0x01, 0x01, 0x74, 0x01, 0x00,
      0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02,
      0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x07, 0x01, 0x00, 0x01, 0x01, 0x00,
      0x01, 0x74, 0x08, 0x04, 0x01, 0x27, 0x00, 0x00, 0x00, 0x2b, 0x0e, 0x63,
      0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x0a, 0x00, 0x10, 0x01, 0x00, 0x05, 0x73, 0x74, 0x61, 0x72,
      0x74, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00,
      0x12, 0x01, 0x00, 0x01, 0x69};
  // Thread new indirect table index out of bounds.
  // (component
  //   (core type $start (func (param i32)))
  //   (core func (canon thread.new-indirect $start (core table 3))))
  std::array<WasmEdge::Byte, 50> ThreadTableWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x05,
      0x01, 0x60, 0x01, 0x7f, 0x00, 0x08, 0x04, 0x01, 0x27, 0x00,
      0x03, 0x00, 0x1b, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e,
      0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x0a,
      0x00, 0x10, 0x01, 0x00, 0x05, 0x73, 0x74, 0x61, 0x72, 0x74};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {TaskReturnWasm, ErrCode::Value::CanonReallocOnBuiltin},
      {ErrorContextWasm, ErrCode::Value::Success},
      {WaitMemoryWasm, ErrCode::Value::ComponentMemoryIndexOutOfBounds},
      {ThreadStartWasm, ErrCode::Value::Success},
      {ThreadStartTypeWasm, ErrCode::Value::ComponentInvalidTypeReference},
      {ThreadStartResultWasm, ErrCode::Value::ComponentInvalidTypeReference},
      {ThreadStartModuleWasm, ErrCode::Value::ComponentInvalidTypeReference},
      {ThreadTableWasm, ErrCode::Value::ComponentIndexOutOfBounds},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }

  // Thread new indirect i64 context needs memory64.
  {
    Configure NoMemory64;
    NoMemory64.addProposal(Proposal::Component);
    NoMemory64.removeProposal(Proposal::Memory64);
    Loader::Loader Loader(NoMemory64);
    auto Unit = Loader.parseWasmUnit(ThreadStartWasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(NoMemory64);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ComponentInvalidTypeReference);
  }
}

TEST(ComponentValidatorTest, CoreModuleTypeDecls) {
  // Test the declarations of a core module type.
  //
  //   1.  Function import names a type that is not a function type.
  //   2.  Tag type index out of bounds.
  //   3.  Tag type with a result.
  //   4.  Outer alias count past the enclosing scopes.
  //   5.  Outer alias type index out of bounds.
  //   6.  Outer alias of a module type.

  // Function import names a type that is not a function type.
  // (component
  //   (core type (module
  //     (type (struct))
  //     (import "a" "f" (func (type 0))))))
  std::array<WasmEdge::Byte, 23> FuncTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x0d, 0x01, 0x50,
      0x02, 0x01, 0x5f, 0x00, 0x00, 0x01, 0x61, 0x01, 0x66, 0x00, 0x00};
  // Tag type index out of bounds.
  // (component
  //   (core type (module
  //     (import "a" "t" (tag (type 3))))))
  std::array<WasmEdge::Byte, 21> TagIndexWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x0b, 0x01,
      0x50, 0x01, 0x00, 0x01, 0x61, 0x01, 0x74, 0x04, 0x00, 0x03};
  // Tag type with a result.
  // (component
  //   (core type (module
  //     (type (func (result i32)))
  //     (import "a" "t" (tag (type 0))))))
  std::array<WasmEdge::Byte, 26> TagResultWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03,
      0x10, 0x01, 0x50, 0x02, 0x01, 0x60, 0x00, 0x01, 0x7f,
      0x00, 0x01, 0x61, 0x01, 0x74, 0x04, 0x00, 0x00};
  // Outer alias count past the enclosing scopes.
  // (component
  //   (core type (module
  //     (alias outer 5 0 (type)))))
  std::array<WasmEdge::Byte, 18> AliasCountWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03,
      0x08, 0x01, 0x50, 0x01, 0x02, 0x10, 0x01, 0x05, 0x00};
  // Outer alias type index out of bounds.
  // (component
  //   (core type (module
  //     (alias outer 1 3 (type)))))
  std::array<WasmEdge::Byte, 18> AliasIndexWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03,
      0x08, 0x01, 0x50, 0x01, 0x02, 0x10, 0x01, 0x01, 0x03};
  // Outer alias of a module type.
  // (component
  //   (core type (module))
  //   (core type (module
  //     (alias outer 1 0 (type)))))
  std::array<WasmEdge::Byte, 20> AliasModuleWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x03, 0x0a,
      0x02, 0x50, 0x00, 0x50, 0x01, 0x02, 0x10, 0x01, 0x01, 0x00};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {FuncTypeWasm, ErrCode::Value::ComponentInvalidTypeReference},
      {TagIndexWasm, ErrCode::Value::ComponentIndexOutOfBounds},
      {TagResultWasm, ErrCode::Value::InvalidTagResultType},
      {AliasCountWasm, ErrCode::Value::ComponentInvalidIndex},
      {AliasIndexWasm, ErrCode::Value::ComponentTypeIndexOutOfBounds},
      {AliasModuleWasm, ErrCode::Value::ComponentInvalidTypeReference},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }
}

TEST(ComponentValidatorTest, FixedLengthList) {
  // Test the length of a fixed-length list type.
  //
  //   1.  Zero length.
  //   2.  Length past the limit.

  // Zero length.
  // (component (type (list u8 0)))
  std::array<WasmEdge::Byte, 14> ZeroWasm{0x00, 0x61, 0x73, 0x6d, 0x0d,
                                          0x00, 0x01, 0x00, 0x07, 0x04,
                                          0x01, 0x67, 0x7d, 0x00};
  // Length past the limit.
  // (component (type (list u8 1073741825)))
  std::array<WasmEdge::Byte, 18> LargeWasm{0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00,
                                           0x01, 0x00, 0x07, 0x08, 0x01, 0x67,
                                           0x7d, 0x81, 0x80, 0x80, 0x80, 0x04};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {ZeroWasm, ErrCode::Value::ComponentInvalidTypeReference},
      {LargeWasm, ErrCode::Value::ComponentFixedListTooLarge},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }
}

TEST(ComponentValidatorTest, ExternDescTypeIndex) {
  // Test the type index of an import description.
  //
  //   1.  Core module type index out of bounds.
  //   2.  Component type index out of bounds.
  //   3.  Component import names a value type.

  // Core module type index out of bounds.
  // (component (import "m" (core module (type 9))))
  std::array<WasmEdge::Byte, 17> CoreTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0a,
      0x07, 0x01, 0x00, 0x01, 0x6d, 0x00, 0x11, 0x09};
  // Component type index out of bounds.
  // (component (import "c" (component (type 9))))
  std::array<WasmEdge::Byte, 16> ComponentWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00,
      0x0a, 0x06, 0x01, 0x00, 0x01, 0x63, 0x04, 0x09};
  // Component import names a value type.
  // (component (type $t u32) (import "c" (component (type $t))))
  std::array<WasmEdge::Byte, 44> NotComponentWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x02, 0x01,
      0x79, 0x0a, 0x06, 0x01, 0x00, 0x01, 0x63, 0x04, 0x00, 0x00, 0x16,
      0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d,
      0x6e, 0x61, 0x6d, 0x65, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {CoreTypeWasm, ErrCode::Value::ComponentTypeIndexOutOfBounds},
      {ComponentWasm, ErrCode::Value::ComponentTypeIndexOutOfBounds},
      {NotComponentWasm, ErrCode::Value::ComponentInvalidTypeReference},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }
}

TEST(ComponentValidatorTest, AliasExportTarget) {
  // Test the target of an export alias.
  //
  //   1.  Type alias of an exported function.
  //   2.  Core instance index out of bounds.
  //   3.  Core function alias of an instance export.
  //   4.  Function alias of a core instance export.

  // Type alias of an exported function.
  // (component
  //   (core module $m (func (export "f")))
  //   (core instance $i (instantiate $m))
  //   (func $f (canon lift (core func $i "f")))
  //   (instance $x (export "f" (func $f)))
  //   (alias export $x "f" (type $t)))
  std::array<WasmEdge::Byte, 154> SortWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2a, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
      0x04, 0x01, 0x02, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x05,
      0x01, 0x40, 0x00, 0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01, 0x00,
      0x01, 0x66, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x08,
      0x01, 0x01, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x06, 0x06, 0x01, 0x03,
      0x00, 0x00, 0x01, 0x66, 0x00, 0x34, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f,
      0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00,
      0x11, 0x01, 0x00, 0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01,
      0x69, 0x01, 0x05, 0x01, 0x01, 0x00, 0x01, 0x66, 0x01, 0x05, 0x03, 0x01,
      0x01, 0x01, 0x74, 0x01, 0x05, 0x05, 0x01, 0x00, 0x01, 0x78};
  // Core instance index out of bounds.
  // (component
  //   (alias core export 9 "f" (core func $f)))
  std::array<WasmEdge::Byte, 42> CoreInstanceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x06, 0x07, 0x01,
      0x00, 0x00, 0x01, 0x09, 0x01, 0x66, 0x00, 0x17, 0x0e, 0x63, 0x6f,
      0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x06, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66};
  // Core function alias of an instance export. wasm-tools has no text for
  // it: the component is encoded by hand.
  // (component
  //   (instance $x)
  //   (alias export $x "f" (core func)))
  std::array<WasmEdge::Byte, 22> CoreSortWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x05, 0x03, 0x01,
      0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x66};
  // Function alias of a core instance export, encoded by hand as well.
  // (component
  //   (core instance $i)
  //   (alias core export $i "f" (func)))
  std::array<WasmEdge::Byte, 21> CoreExportSortWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x02, 0x03, 0x01,
      0x01, 0x00, 0x06, 0x06, 0x01, 0x01, 0x01, 0x00, 0x01, 0x66};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {SortWasm, ErrCode::Value::ComponentUnknownExport},
      {CoreInstanceWasm, ErrCode::Value::ComponentIndexOutOfBounds},
      {CoreSortWasm, ErrCode::Value::ComponentUnknownExport},
      {CoreExportSortWasm, ErrCode::Value::ComponentInvalidTypeReference},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }
}

TEST(ComponentValidatorTest, OuterAliasTypeBoundary) {
  // Test outer aliases of a type across the boundary of a type.
  //
  //   1.  Resource type aliased from a component type.
  //   2.  Borrow of the resource aliased from a component type.
  //   3.  Instance type inside a component type.
  //   4.  Component type inside an instance type.
  //   5.  Resource type aliased from an instance type.
  //   6.  Type with no resource aliased from a component type.

  // Resource type aliased from a component type.
  // (component
  //   (type (resource (rep i32)))
  //   (type (component (alias outer 1 0 (type)))))
  std::array<WasmEdge::Byte, 21> ResourceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0b, 0x02,
      0x3f, 0x7f, 0x00, 0x41, 0x01, 0x02, 0x03, 0x02, 0x01, 0x00};
  // Borrow of the resource aliased from a component type.
  // (component
  //   (type (resource (rep i32)))
  //   (type (borrow 0))
  //   (type (component (alias outer 1 1 (type)))))
  std::array<WasmEdge::Byte, 23> BorrowWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0d, 0x03, 0x3f,
      0x7f, 0x00, 0x68, 0x00, 0x41, 0x01, 0x02, 0x03, 0x02, 0x01, 0x01};
  // Instance type inside a component type.
  // (component
  //   (type (resource (rep i32)))
  //   (type (component (type (instance (alias outer 2 0 (type)))))))
  std::array<WasmEdge::Byte, 24> InstanceInComponentWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0e, 0x02, 0x3f,
      0x7f, 0x00, 0x41, 0x01, 0x01, 0x42, 0x01, 0x02, 0x03, 0x02, 0x02, 0x00};
  // Component type inside an instance type.
  // (component
  //   (type (resource (rep i32)))
  //   (type (instance (type (component (alias outer 2 0 (type)))))))
  std::array<WasmEdge::Byte, 24> ComponentInInstanceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0e, 0x02, 0x3f,
      0x7f, 0x00, 0x42, 0x01, 0x01, 0x41, 0x01, 0x02, 0x03, 0x02, 0x02, 0x00};
  // Resource type aliased from an instance type.
  // (component
  //   (type (resource (rep i32)))
  //   (type (instance (alias outer 1 0 (type)))))
  std::array<WasmEdge::Byte, 21> InstanceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0b, 0x02,
      0x3f, 0x7f, 0x00, 0x42, 0x01, 0x02, 0x03, 0x02, 0x01, 0x00};
  // Type with no resource aliased from a component type.
  // (component
  //   (type (record (field "x" u32)))
  //   (type (component (alias outer 1 0 (type)))))
  std::array<WasmEdge::Byte, 23> NoResourceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0d, 0x02, 0x72,
      0x01, 0x01, 0x78, 0x79, 0x41, 0x01, 0x02, 0x03, 0x02, 0x01, 0x00};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {ResourceWasm, ErrCode::Value::ComponentAliasResourceLeak},
      {BorrowWasm, ErrCode::Value::ComponentAliasResourceLeak},
      {InstanceInComponentWasm, ErrCode::Value::ComponentAliasResourceLeak},
      {ComponentInInstanceWasm, ErrCode::Value::ComponentAliasResourceLeak},
      {InstanceWasm, ErrCode::Value::Success},
      {NoResourceWasm, ErrCode::Value::Success},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }
}

TEST(ComponentValidatorTest, InstantiateArgTypeMatch) {
  // Test the type match of instantiation arguments from binaries.
  //
  //   1.  Resource type equal to an imported resource.
  //   2.  Another resource type.
  //   3.  Value type where a resource type is expected.
  //   4.  Instance type equal to an instance type.
  //   5.  Value type where an instance type is expected.
  //   6.  Component type equal to a component type.
  //   7.  Value type where a component type is expected.
  //   8.  Function type equal to a function type.
  //   9.  Value type where a function type is expected.
  //   10. Function with a list parameter of another length.
  //   11. Function with an own parameter where a borrow is expected.
  //   12. Component with an import that the component type lacks.
  //   13. Component without an export of the component type.

  // Resource type equal to an imported resource.
  // (component
  //   (component $c
  //     (import "r" (type $r (sub resource)))
  //     (import "s" (type (eq $r))))
  //   (type $x (resource (rep i32)))
  //   (instance (instantiate $c (with "r" (type $x)) (with "s" (type $x)))))
  std::array<WasmEdge::Byte, 111> ResourceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x04, 0x32, 0x00, 0x61,
      0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0a, 0x0c, 0x02, 0x00, 0x01, 0x72,
      0x03, 0x01, 0x00, 0x01, 0x73, 0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63,
      0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x00, 0x02, 0x01, 0x63, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x72,
      0x07, 0x04, 0x01, 0x3f, 0x7f, 0x00, 0x05, 0x0c, 0x01, 0x00, 0x00, 0x02,
      0x01, 0x72, 0x03, 0x00, 0x01, 0x73, 0x03, 0x00, 0x00, 0x1d, 0x0e, 0x63,
      0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x78, 0x01, 0x05, 0x04, 0x01,
      0x00, 0x01, 0x63};
  // Another resource type.
  // (component
  //   (component $c
  //     (import "r" (type $r (sub resource)))
  //     (import "s" (type (eq $r))))
  //   (type $x (resource (rep i32)))
  //   (type $y (resource (rep i32)))
  //   (instance (instantiate $c (with "r" (type $x)) (with "s" (type $y)))))
  std::array<WasmEdge::Byte, 117> OtherResourceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x04, 0x32, 0x00, 0x61,
      0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0a, 0x0c, 0x02, 0x00, 0x01, 0x72,
      0x03, 0x01, 0x00, 0x01, 0x73, 0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63,
      0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x00, 0x02, 0x01, 0x63, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x72,
      0x07, 0x07, 0x02, 0x3f, 0x7f, 0x00, 0x3f, 0x7f, 0x00, 0x05, 0x0c, 0x01,
      0x00, 0x00, 0x02, 0x01, 0x72, 0x03, 0x00, 0x01, 0x73, 0x03, 0x01, 0x00,
      0x20, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d,
      0x6e, 0x61, 0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00, 0x01, 0x78, 0x01,
      0x01, 0x79, 0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Value type where a resource type is expected.
  // (component
  //   (component $c
  //     (import "r" (type $r (sub resource)))
  //     (import "s" (type (eq $r))))
  //   (type $x (resource (rep i32)))
  //   (type $u u32)
  //   (instance (instantiate $c (with "r" (type $x)) (with "s" (type $u)))))
  std::array<WasmEdge::Byte, 115> NotResourceWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x04, 0x32, 0x00, 0x61,
      0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0a, 0x0c, 0x02, 0x00, 0x01, 0x72,
      0x03, 0x01, 0x00, 0x01, 0x73, 0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63,
      0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x00, 0x02, 0x01, 0x63, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x72,
      0x07, 0x05, 0x02, 0x3f, 0x7f, 0x00, 0x79, 0x05, 0x0c, 0x01, 0x00, 0x00,
      0x02, 0x01, 0x72, 0x03, 0x00, 0x01, 0x73, 0x03, 0x01, 0x00, 0x20, 0x0e,
      0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61,
      0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00, 0x01, 0x78, 0x01, 0x01, 0x75,
      0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Instance type equal to an instance type.
  // (component
  //   (type $t (instance))
  //   (component $c
  //     (alias outer 1 $t (type $t))
  //     (import "t" (type (eq $t))))
  //   (type $a (instance))
  //   (instance (instantiate $c (with "t" (type $a)))))
  std::array<WasmEdge::Byte, 116> InstanceTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x03, 0x01, 0x42,
      0x00, 0x04, 0x34, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x06,
      0x05, 0x01, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x07, 0x01, 0x00, 0x01, 0x74,
      0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e,
      0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x63,
      0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74, 0x07, 0x03, 0x01, 0x42, 0x00,
      0x05, 0x08, 0x01, 0x00, 0x00, 0x01, 0x01, 0x74, 0x03, 0x01, 0x00, 0x20,
      0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
      0x61, 0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00, 0x01, 0x74, 0x01, 0x01,
      0x61, 0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Value type where an instance type is expected.
  // (component
  //   (type $t (instance))
  //   (component $c
  //     (alias outer 1 $t (type $t))
  //     (import "t" (type (eq $t))))
  //   (type $a u32)
  //   (instance (instantiate $c (with "t" (type $a)))))
  std::array<WasmEdge::Byte, 115> NotInstanceTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x03, 0x01, 0x42,
      0x00, 0x04, 0x34, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x06,
      0x05, 0x01, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x07, 0x01, 0x00, 0x01, 0x74,
      0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e,
      0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x63,
      0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74, 0x07, 0x02, 0x01, 0x79, 0x05,
      0x08, 0x01, 0x00, 0x00, 0x01, 0x01, 0x74, 0x03, 0x01, 0x00, 0x20, 0x0e,
      0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61,
      0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00, 0x01, 0x74, 0x01, 0x01, 0x61,
      0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Component type equal to a component type.
  // (component
  //   (type $t (component))
  //   (component $c
  //     (alias outer 1 $t (type $t))
  //     (import "t" (type (eq $t))))
  //   (type $a (component))
  //   (instance (instantiate $c (with "t" (type $a)))))
  std::array<WasmEdge::Byte, 116> ComponentTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x03, 0x01, 0x41,
      0x00, 0x04, 0x34, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x06,
      0x05, 0x01, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x07, 0x01, 0x00, 0x01, 0x74,
      0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e,
      0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x63,
      0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74, 0x07, 0x03, 0x01, 0x41, 0x00,
      0x05, 0x08, 0x01, 0x00, 0x00, 0x01, 0x01, 0x74, 0x03, 0x01, 0x00, 0x20,
      0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
      0x61, 0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00, 0x01, 0x74, 0x01, 0x01,
      0x61, 0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Value type where a component type is expected.
  // (component
  //   (type $t (component))
  //   (component $c
  //     (alias outer 1 $t (type $t))
  //     (import "t" (type (eq $t))))
  //   (type $a u32)
  //   (instance (instantiate $c (with "t" (type $a)))))
  std::array<WasmEdge::Byte, 115> NotComponentTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x03, 0x01, 0x41,
      0x00, 0x04, 0x34, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x06,
      0x05, 0x01, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x07, 0x01, 0x00, 0x01, 0x74,
      0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e,
      0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x63,
      0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74, 0x07, 0x02, 0x01, 0x79, 0x05,
      0x08, 0x01, 0x00, 0x00, 0x01, 0x01, 0x74, 0x03, 0x01, 0x00, 0x20, 0x0e,
      0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61,
      0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00, 0x01, 0x74, 0x01, 0x01, 0x61,
      0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Function type equal to a function type.
  // (component
  //   (type $t (func))
  //   (component $c
  //     (alias outer 1 $t (type $t))
  //     (import "t" (type (eq $t))))
  //   (type $a (func))
  //   (instance (instantiate $c (with "t" (type $a)))))
  std::array<WasmEdge::Byte, 120> FuncTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x05, 0x01, 0x40,
      0x00, 0x01, 0x00, 0x04, 0x34, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01,
      0x00, 0x06, 0x05, 0x01, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x07, 0x01, 0x00,
      0x01, 0x74, 0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70,
      0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02,
      0x01, 0x63, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74, 0x07, 0x05, 0x01,
      0x40, 0x00, 0x01, 0x00, 0x05, 0x08, 0x01, 0x00, 0x00, 0x01, 0x01, 0x74,
      0x03, 0x01, 0x00, 0x20, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65,
      0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00,
      0x01, 0x74, 0x01, 0x01, 0x61, 0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Value type where a function type is expected.
  // (component
  //   (type $t (func))
  //   (component $c
  //     (alias outer 1 $t (type $t))
  //     (import "t" (type (eq $t))))
  //   (type $a u32)
  //   (instance (instantiate $c (with "t" (type $a)))))
  std::array<WasmEdge::Byte, 117> NotFuncTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x05, 0x01, 0x40,
      0x00, 0x01, 0x00, 0x04, 0x34, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01,
      0x00, 0x06, 0x05, 0x01, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x07, 0x01, 0x00,
      0x01, 0x74, 0x03, 0x00, 0x00, 0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70,
      0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02,
      0x01, 0x63, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x74, 0x07, 0x02, 0x01,
      0x79, 0x05, 0x08, 0x01, 0x00, 0x00, 0x01, 0x01, 0x74, 0x03, 0x01, 0x00,
      0x20, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d,
      0x6e, 0x61, 0x6d, 0x65, 0x01, 0x08, 0x03, 0x02, 0x00, 0x01, 0x74, 0x01,
      0x01, 0x61, 0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Function with a list parameter of another length.
  // (component
  //   (import "g" (func $g (param "x" (list u8 3))))
  //   (component $c (import "f" (func (param "x" (list u8 2)))))
  //   (instance (instantiate $c (with "f" (func $g)))))
  std::array<WasmEdge::Byte, 122> ListLengthWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0b, 0x02, 0x67,
      0x7d, 0x03, 0x40, 0x01, 0x01, 0x78, 0x00, 0x01, 0x00, 0x0a, 0x06, 0x01,
      0x00, 0x01, 0x67, 0x01, 0x01, 0x04, 0x32, 0x00, 0x61, 0x73, 0x6d, 0x0d,
      0x00, 0x01, 0x00, 0x07, 0x0b, 0x02, 0x67, 0x7d, 0x02, 0x40, 0x01, 0x01,
      0x78, 0x00, 0x01, 0x00, 0x0a, 0x06, 0x01, 0x00, 0x01, 0x66, 0x01, 0x01,
      0x00, 0x13, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74,
      0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x63, 0x05, 0x08, 0x01,
      0x00, 0x00, 0x01, 0x01, 0x66, 0x01, 0x00, 0x00, 0x1d, 0x0e, 0x63, 0x6f,
      0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65,
      0x01, 0x05, 0x01, 0x01, 0x00, 0x01, 0x67, 0x01, 0x05, 0x04, 0x01, 0x00,
      0x01, 0x63};
  // Function with an own parameter where a borrow is expected.
  // (component
  //   (import "r" (type $r (sub resource)))
  //   (import "g" (func $g (param "x" (own $r))))
  //   (component $c
  //     (import "r" (type $r (sub resource)))
  //     (import "f" (func (param "x" (borrow $r)))))
  //   (instance (instantiate $c (with "r" (type $r)) (with "f" (func $g)))))
  std::array<WasmEdge::Byte, 154> BorrowWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0a, 0x06, 0x01, 0x00,
      0x01, 0x72, 0x03, 0x01, 0x07, 0x0a, 0x02, 0x69, 0x00, 0x40, 0x01, 0x01,
      0x78, 0x01, 0x01, 0x00, 0x0a, 0x06, 0x01, 0x00, 0x01, 0x67, 0x01, 0x02,
      0x04, 0x40, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x0a, 0x06,
      0x01, 0x00, 0x01, 0x72, 0x03, 0x01, 0x07, 0x0a, 0x02, 0x68, 0x00, 0x40,
      0x01, 0x01, 0x78, 0x01, 0x01, 0x00, 0x0a, 0x06, 0x01, 0x00, 0x01, 0x66,
      0x01, 0x02, 0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65,
      0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x63, 0x01,
      0x05, 0x03, 0x01, 0x00, 0x01, 0x72, 0x05, 0x0c, 0x01, 0x00, 0x00, 0x02,
      0x01, 0x72, 0x03, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00, 0x24, 0x0e, 0x63,
      0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x05, 0x01, 0x01, 0x00, 0x01, 0x67, 0x01, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x72, 0x01, 0x05, 0x04, 0x01, 0x00, 0x01, 0x63};
  // Component with an import that the component type lacks.
  // (component
  //   (component $c
  //     (import "x" (component (import "a" (func)) (export "b" (func)))))
  //   (component $d (import "z" (func $f)) (export "b" (func $f)))
  //   (instance (instantiate $c (with "x" (component $d)))))
  std::array<WasmEdge::Byte, 173> ExtraImportWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x04, 0x40, 0x00, 0x61,
      0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x19, 0x01, 0x41, 0x04, 0x01,
      0x40, 0x00, 0x01, 0x00, 0x03, 0x00, 0x01, 0x61, 0x01, 0x00, 0x01, 0x40,
      0x00, 0x01, 0x00, 0x04, 0x00, 0x01, 0x62, 0x01, 0x01, 0x0a, 0x06, 0x01,
      0x00, 0x01, 0x78, 0x04, 0x00, 0x00, 0x13, 0x0e, 0x63, 0x6f, 0x6d, 0x70,
      0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02,
      0x01, 0x63, 0x04, 0x3c, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00,
      0x07, 0x05, 0x01, 0x40, 0x00, 0x01, 0x00, 0x0a, 0x06, 0x01, 0x00, 0x01,
      0x7a, 0x01, 0x00, 0x0b, 0x07, 0x01, 0x00, 0x01, 0x62, 0x01, 0x00, 0x00,
      0x00, 0x1a, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74,
      0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x64, 0x01, 0x05, 0x01,
      0x01, 0x00, 0x01, 0x66, 0x05, 0x08, 0x01, 0x00, 0x00, 0x01, 0x01, 0x78,
      0x04, 0x01, 0x00, 0x19, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65,
      0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x08, 0x04, 0x02, 0x00,
      0x01, 0x63, 0x01, 0x01, 0x64};
  // Component without an export of the component type.
  // (component
  //   (component $c
  //     (import "x" (component (import "a" (func)) (export "b" (func)))))
  //   (component $d)
  //   (instance (instantiate $c (with "x" (component $d)))))
  std::array<WasmEdge::Byte, 142> NoExportWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x04, 0x40, 0x00, 0x61,
      0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x19, 0x01, 0x41, 0x04, 0x01,
      0x40, 0x00, 0x01, 0x00, 0x03, 0x00, 0x01, 0x61, 0x01, 0x00, 0x01, 0x40,
      0x00, 0x01, 0x00, 0x04, 0x00, 0x01, 0x62, 0x01, 0x01, 0x0a, 0x06, 0x01,
      0x00, 0x01, 0x78, 0x04, 0x00, 0x00, 0x13, 0x0e, 0x63, 0x6f, 0x6d, 0x70,
      0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02,
      0x01, 0x63, 0x04, 0x1d, 0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00,
      0x00, 0x13, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74,
      0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x64, 0x05, 0x08, 0x01,
      0x00, 0x00, 0x01, 0x01, 0x78, 0x04, 0x01, 0x00, 0x19, 0x0e, 0x63, 0x6f,
      0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65,
      0x01, 0x08, 0x04, 0x02, 0x00, 0x01, 0x63, 0x01, 0x01, 0x64};

  const std::pair<Span<const uint8_t>, ErrCode::Value> Cases[] = {
      {ResourceWasm, ErrCode::Value::Success},
      {OtherResourceWasm, ErrCode::Value::ComponentResourceMismatch},
      {NotResourceWasm, ErrCode::Value::ComponentExpectedResource},
      {InstanceTypeWasm, ErrCode::Value::Success},
      {NotInstanceTypeWasm, ErrCode::Value::ComponentTypeMismatch},
      {ComponentTypeWasm, ErrCode::Value::Success},
      {NotComponentTypeWasm, ErrCode::Value::ComponentTypeMismatch},
      {FuncTypeWasm, ErrCode::Value::Success},
      {NotFuncTypeWasm, ErrCode::Value::ComponentTypeMismatch},
      {ListLengthWasm, ErrCode::Value::ComponentTypeMismatch},
      {BorrowWasm, ErrCode::Value::ComponentExpectedBorrow},
      {ExtraImportWasm, ErrCode::Value::ComponentMissingExpectedImport},
      {NoExportWasm, ErrCode::Value::ComponentMissingExpectedExport},
  };
  for (size_t I = 0; I < std::size(Cases); ++I) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Cases[I].first);
    ASSERT_TRUE(Unit) << I;
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    if (Cases[I].second == ErrCode::Value::Success) {
      EXPECT_TRUE(Res) << I;
    } else {
      ASSERT_FALSE(Res) << I;
      EXPECT_EQ(Res.error(), Cases[I].second) << I;
    }
  }
}

TEST(ComponentValidatorTest, CoreModuleSection) {
  // Test the core module section.
  //
  //   1.  Function import with a type index out of bounds.
  //   2.  Two memories without the multi-memory proposal.
  //   3.  Two tables without the reference types proposal.

  // Function import with a type index out of bounds.
  {
    // (component
    //   (core module (import "a" "f" (func (type 5)))))
    std::array<WasmEdge::Byte, 27> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01,
        0x11, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        0x02, 0x07, 0x01, 0x01, 0x61, 0x01, 0x66, 0x00, 0x05};
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Wasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::InvalidTypeIdx);
  }

  // Two memories without the multi-memory proposal.
  {
    // (component
    //   (core module (memory 1) (memory 1)))
    std::array<WasmEdge::Byte, 25> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01,
        0x0f, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        0x05, 0x05, 0x02, 0x00, 0x01, 0x00, 0x01};
    Configure Other = Conf;
    Other.removeProposal(Proposal::MultiMemories);
    Loader::Loader Loader(Other);
    auto Unit = Loader.parseWasmUnit(Wasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Other);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MultiMemories);
  }

  // Two tables without the reference types proposal.
  {
    // (component
    //   (core module (table 1 funcref) (table 1 funcref)))
    std::array<WasmEdge::Byte, 27> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01,
        0x11, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        0x04, 0x07, 0x02, 0x70, 0x00, 0x01, 0x70, 0x00, 0x01};
    Configure Other = Conf;
    Other.removeProposal(Proposal::ReferenceTypes);
    Loader::Loader Loader(Other);
    auto Unit = Loader.parseWasmUnit(Wasm);
    ASSERT_TRUE(Unit);
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Other);
    auto Res = V.validate(*Comp);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MultiTables);
  }
}

TEST(ComponentValidatorTest, InstanceExportOrder) {
  // Test the export order of an instantiated component.
  //
  //   1.  A nested component exports a type, then a function that uses it.
  //   2.  An imported component type does the same.

  const auto Validate = [](Span<const WasmEdge::Byte> Wasm) {
    Loader::Loader Loader(Conf);
    auto Unit = Loader.parseWasmUnit(Wasm);
    EXPECT_TRUE(Unit);
    if (!Unit) {
      return false;
    }
    auto &Comp = std::get<std::unique_ptr<AST::Component::Component>>(*Unit);
    Validator::Validator V(Conf);
    return static_cast<bool>(V.validate(*Comp));
  };

  // A nested component exports a type, then a function that uses it.
  {
    // (component
    //   (core module $m (func (export "f") (param i32)))
    //   (core instance $i (instantiate $m))
    //   (type $e (enum "a" "b"))
    //   (func $f (param "s" $e) (canon lift (core func $i "f")))
    //   (component $shim
    //     (type $e (enum "a" "b"))
    //     (import "import-type-e" (type $ie (eq $e)))
    //     (import "import-func-f" (func $g (param "s" $ie)))
    //     (export $x "convert-args" (type $ie))
    //     (export "convert" (func $g) (func (param "s" $x))))
    //   (instance $inst (instantiate $shim
    //     (with "import-func-f" (func $f))
    //     (with "import-type-e" (type $e))))
    //   (export "kit" (instance $inst)))
    std::array<WasmEdge::Byte, 247> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x20, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x01, 0x7f,
        0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00,
        0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00,
        0x07, 0x0e, 0x02, 0x6d, 0x02, 0x01, 0x61, 0x01, 0x62, 0x40, 0x01, 0x01,
        0x73, 0x00, 0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01,
        0x66, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x04, 0x73, 0x00,
        0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x07, 0x01, 0x6d, 0x02,
        0x01, 0x61, 0x01, 0x62, 0x0a, 0x13, 0x01, 0x00, 0x0d, 0x69, 0x6d, 0x70,
        0x6f, 0x72, 0x74, 0x2d, 0x74, 0x79, 0x70, 0x65, 0x2d, 0x65, 0x03, 0x00,
        0x00, 0x07, 0x08, 0x01, 0x40, 0x01, 0x01, 0x73, 0x01, 0x01, 0x00, 0x0a,
        0x12, 0x01, 0x00, 0x0d, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x2d, 0x66,
        0x75, 0x6e, 0x63, 0x2d, 0x66, 0x01, 0x02, 0x0b, 0x12, 0x01, 0x00, 0x0c,
        0x63, 0x6f, 0x6e, 0x76, 0x65, 0x72, 0x74, 0x2d, 0x61, 0x72, 0x67, 0x73,
        0x03, 0x01, 0x00, 0x07, 0x08, 0x01, 0x40, 0x01, 0x01, 0x73, 0x03, 0x01,
        0x00, 0x0b, 0x0f, 0x01, 0x00, 0x07, 0x63, 0x6f, 0x6e, 0x76, 0x65, 0x72,
        0x74, 0x01, 0x00, 0x01, 0x01, 0x04, 0x05, 0x24, 0x01, 0x00, 0x00, 0x02,
        0x0d, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x2d, 0x66, 0x75, 0x6e, 0x63,
        0x2d, 0x66, 0x01, 0x00, 0x0d, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x2d,
        0x74, 0x79, 0x70, 0x65, 0x2d, 0x65, 0x03, 0x00, 0x0b, 0x09, 0x01, 0x00,
        0x03, 0x6b, 0x69, 0x74, 0x05, 0x00, 0x00};
    EXPECT_TRUE(Validate(Wasm));
  }

  // An imported component type does the same.
  {
    // (component
    //   (import "c" (component $c
    //     (type $e (enum "a" "b"))
    //     (export "convert-args" (type $x (eq $e)))
    //     (export "convert" (func (param "s" $x)))))
    //   (instance $inst (instantiate $c))
    //   (export "kit" (instance $inst)))
    std::array<WasmEdge::Byte, 83> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x30, 0x01, 0x41,
        0x04, 0x01, 0x6d, 0x02, 0x01, 0x61, 0x01, 0x62, 0x04, 0x00, 0x0c, 0x63,
        0x6f, 0x6e, 0x76, 0x65, 0x72, 0x74, 0x2d, 0x61, 0x72, 0x67, 0x73, 0x03,
        0x00, 0x00, 0x01, 0x40, 0x01, 0x01, 0x73, 0x01, 0x01, 0x00, 0x04, 0x00,
        0x07, 0x63, 0x6f, 0x6e, 0x76, 0x65, 0x72, 0x74, 0x01, 0x02, 0x0a, 0x06,
        0x01, 0x00, 0x01, 0x63, 0x04, 0x00, 0x05, 0x04, 0x01, 0x00, 0x00, 0x00,
        0x0b, 0x09, 0x01, 0x00, 0x03, 0x6b, 0x69, 0x74, 0x05, 0x00, 0x00};
    EXPECT_TRUE(Validate(Wasm));
  }
}

} // namespace
