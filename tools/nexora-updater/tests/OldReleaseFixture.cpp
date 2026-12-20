// Disposable 0.5.2 test release binding backed by the real native storage engine.
// This is never installed or published as a product artifact.
#include "core/DocEngine.h"
#include <pybind11/pybind11.h>
namespace py = pybind11;
using namespace nexora::core;
PYBIND11_MODULE(nexoradb, m) {
    m.attr("__version__") = "0.5.2";
    m.def("build_info", [] {
        py::dict d;
        d["project_version"] = "0.5.2";
        return d;
    });
    py::class_<DBResult>(m, "DBResult")
        .def_readonly("success", &DBResult::success)
        .def_readonly("data", &DBResult::data)
        .def_readonly("error_msg", &DBResult::error_msg);
    py::class_<DocEngine>(m, "DocEngine")
        .def(py::init([](const std::string &path) { return std::make_unique<DocEngine>(path); }))
        .def("create_collection",
             [](DocEngine &db, const std::string &name) { return db.CreateCollection(name); })
        .def("insert_one", &DocEngine::InsertOne)
        .def("find_by_id", &DocEngine::FindById)
        .def("format_versions", &DocEngine::FormatVersions)
        .def("upgrade_format_manifest", &DocEngine::UpgradeFormatManifest)
        .def("migrate_legacy_documents",
             [](DocEngine &db) { return db.MigrateLegacyDocuments(1000, 4 * 1024 * 1024); })
        .def("get_collection_size", &DocEngine::GetCollectionSize)
        .def("prepare_shutdown", &DocEngine::PrepareShutdown);
}
