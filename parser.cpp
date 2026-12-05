#include <pybind11/pybind11.h>
#include<fstream>
#include<stdexcept>
#include<string>
#include<cstdlib>
using namespace std;
namespace py = pybind11;

py :: tuple parse_trades(const string &filepath){
    ifstream file(filepath, ios::binary | ios::ate);
    if(!file){
        throw runtime_error("Could not open file." + filepath);
    }
    streamsize size = file.tellg();
    file.seekg(0, ios::beg);
    string buffer(size, '\0');
    if(!file.read(&buffer[0], size)){
        throw runtime_error("Failed to read file");
    }
    const char *p = buffer.data();
    const char *end = p + buffer.size();

    while(p < end && *p != '\n') p++;
    if(p < end) p++;
    long long rows = 0;
    double total_revenue = 0.0;
    while(p < end){
        while(p < end && *p != ',') p++;
        if(p >= end) break;
        p++;

        while(p < end && *p != ',') p++;
        if(p >= end) break;
        p++;

        char *next = nullptr;
        double price = strtod(p, &next);
        p = next;
        if(p < end && *p == ',') p++;

        long qty = strtol(p, &next, 10);
        p = next;

        while(p< end && *p != '\n') p++;
        if(p< end) p++;

        total_revenue += price * qty;
        rows++;
    }
    return py::make_tuple(rows, total_revenue);
}

PYBIND11_MODULE(fastparser, m){
    m.doc() = "Hand-coded CPP CSV PARSER";
    m.def("parse_trades", &parse_trades, "Parse trades CSV and return (rows, total_revenue)");
}
