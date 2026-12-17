//! Minimal no-op stand-in for hdf5-pure on 32-bit targets without 64-bit
//! atomics. The player does not feed SOFA files; CDF-1 HRIR parsing stays in
//! openjoc-sofa, and the HDF5 branch simply reports an invalid container.
use std::collections::HashMap;

#[derive(Clone, Debug)]
pub enum DType {
    F32,
    F64,
}

#[derive(Clone, Debug)]
pub enum AttrValue {
    Text(String),
    Other,
}

impl AttrValue {
    pub fn as_str(&self) -> Option<&str> {
        match self {
            AttrValue::Text(s) => Some(s),
            AttrValue::Other => None,
        }
    }
}

#[derive(Clone, Debug)]
pub struct Node;

impl Node {
    pub fn attrs(&self) -> Result<HashMap<String, AttrValue>, ()> {
        Err(())
    }
}

#[derive(Clone, Debug)]
pub struct Dataset;

impl Dataset {
    pub fn shape(&self) -> Result<Vec<u64>, ()> {
        Err(())
    }
    pub fn dtype(&self) -> Result<DType, ()> {
        Err(())
    }
    pub fn chunk_shape(&self) -> Result<Option<Vec<u64>>, ()> {
        Err(())
    }
    pub fn attrs(&self) -> Result<HashMap<String, AttrValue>, ()> {
        Err(())
    }
    pub fn read_f64(&self) -> Result<Vec<f64>, ()> {
        Err(())
    }
    pub fn read_f64_rows(&self, _row: u64, _count: usize) -> Result<Vec<f64>, ()> {
        Err(())
    }
}

#[derive(Clone, Debug)]
pub struct File;

impl File {
    pub fn from_bytes(_data: Vec<u8>) -> Result<Self, ()> {
        Err(())
    }
    pub fn root(&self) -> Node {
        Node
    }
    pub fn dataset(&self, _path: &str) -> Result<Dataset, ()> {
        Err(())
    }
}

pub fn is_hdf5_bytes(_data: &[u8]) -> bool {
    false
}
